// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <csignal>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/socket.h>
#include "base/timer.h"
#include <memory>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <unistd.h>

#include "base/event_loop.h"
#include "base/i18n.h"
#include "base/locale.h"
#include "core/compositor_options.h"
#include "core/compositor_shell.h"
#include "core/logging.h"
#include "core/main_loop.h"
#include "core/malloc_policy.h"
#include "core/scoped_fd.h"
#include "scene/motion.h"

namespace {

// SIGHUP comes when the session leader exits; dying of it would skip the
// teardown that leaves the last frame on screen.
int createSignalFd()
{
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);

    if (sigprocmask(SIG_BLOCK, &mask, nullptr) != 0)
        return -1;

    return signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
}


// Development-only transaction broker transport.
// No credential bytes are exchanged.

class AuthorizationBroker
{
public:
    AuthorizationBroker(
            int fd,
            nord::core::CompositorShell *shell,
            nord::base::EventLoop *loop)
        : m_fd(fd)
        , m_shell(shell)
        , m_timer(loop)
    {
    }

    ~AuthorizationBroker()
    {
        m_timer.stop();

        if (m_fd >= 0)
            close(m_fd);
    }

    bool start()
    {
        struct ucred peer {};
        socklen_t length = sizeof(peer);

        int type = 0;
        socklen_t typeLength = sizeof(type);

        if (getsockopt(m_fd, SOL_SOCKET, SO_PEERCRED,
                       &peer, &length) != 0
            || peer.uid != 0
            || getsockopt(m_fd, SOL_SOCKET, SO_TYPE,
                          &type, &typeLength) != 0
            || type != SOCK_SEQPACKET) {
            return false;
        }

        const int flags = fcntl(m_fd, F_GETFL);

        if (flags < 0
            || fcntl(m_fd, F_SETFL, flags | O_NONBLOCK) < 0)
            return false;

        m_timer.setSingleShot(false);
        m_timer.onTimeout = [this] { poll(); };
        m_timer.start(std::chrono::milliseconds(50));

        CF_INFO(cfWayland)
                << "PASS: Private root authorization channel connected";

        return true;
    }

private:
    static bool hex(const std::string &value, size_t size)
    {
        return value.size() == size
                && std::all_of(
                    value.begin(), value.end(),
                    [](unsigned char c) {
                        return (c >= '0' && c <= '9')
                                || (c >= 'a' && c <= 'f');
                    });
    }

    static bool printable(const std::string &value, size_t max)
    {
        return !value.empty() && value.size() <= max
                && std::all_of(
                    value.begin(), value.end(),
                    [](unsigned char c) {
                        return c >= 32 && c <= 126;
                    });
    }

    void disconnect()
    {
        m_timer.stop();

        if (m_pending && m_shell->brokerAuthorizationActive())
            m_shell->endAuthorizationPreview();

        m_pending = false;

        if (m_fd >= 0) {
            close(m_fd);
            m_fd = -1;
        }
    }

    void respond(bool approved)
    {
        const std::string message =
                "NORD-AUTH-RESULT-1\n"
                + m_nonce + "\n"
                + m_digest + "\n"
                + (approved ? "approved" : "cancelled");

        const ssize_t sent = send(
                m_fd,
                message.data(),
                message.size(),
                MSG_NOSIGNAL);

        if (sent != static_cast<ssize_t>(message.size())) {
            disconnect();
            return;
        }

        m_pending = false;

        if (m_shell->brokerAuthorizationActive())
            m_shell->endAuthorizationPreview();

        CF_INFO(cfWayland)
                << "PASS: Transaction-bound preview response sent";
    }

    void poll()
    {
        std::array<char, 1024> data {};

        const ssize_t length = recv(
                m_fd,
                data.data(),
                data.size(),
                MSG_DONTWAIT | MSG_TRUNC);

        if (length == 0) {
            disconnect();
            return;
        }

        if (length < 0
            && errno != EAGAIN
            && errno != EWOULDBLOCK
            && errno != EINTR) {
            disconnect();
            return;
        }

        if (length > 0) {
            if (m_pending
                || length >= static_cast<ssize_t>(data.size())) {
                disconnect();
                return;
            }

            const std::string packet(data.data(), size_t(length));

            std::vector<std::string> fields;

            size_t start = 0;

            for (;;) {
                const auto end = packet.find('\n', start);

                fields.push_back(packet.substr(start, end - start));

                if (end == std::string::npos)
                    break;

                start = end + 1;
            }

            if (fields.size() != 6
                || fields[0] != "NORD-AUTH-PREVIEW-1"
                || !hex(fields[1], 32)
                || !hex(fields[2], 64)
                || !printable(fields[3], 64)
                || (fields[4] != "Install"
                    && fields[4] != "Publish")
                || !printable(fields[5], 80)) {
                disconnect();
                return;
            }

            m_nonce = fields[1];
            m_digest = fields[2];

            if (!m_shell->beginBrokerAuthorization(
                        fields[3], fields[4], fields[5])) {
                respond(false);
                return;
            }

            m_pending = true;

            m_deadline =
                    std::chrono::steady_clock::now()
                    + std::chrono::seconds(90);

            CF_INFO(cfWayland)
                    << "PASS: Private authorization request displayed";
        }

        if (!m_pending)
            return;

        if (!m_shell->brokerAuthorizationActive()
            || std::chrono::steady_clock::now() >= m_deadline) {
            respond(false);
            return;
        }

        if (auto decision = m_shell->takeBrokerDecision())
            respond(*decision);
    }

    int m_fd;
    nord::core::CompositorShell *m_shell;
    nord::base::Timer m_timer;

    bool m_pending = false;
    std::string m_nonce;
    std::string m_digest;

    std::chrono::steady_clock::time_point m_deadline;
};

} // namespace

int main(int argc, char *argv[])
{
    nord::core::applyMallocPolicy();
    signal(SIGPIPE, SIG_IGN);
    // Set now, not only once the embedded toolkit sets it for the lock screen.
    nord::base::Locale::setProcessLocale();
    nord::i18n::setDomain("cutefish-compositor");
    const nord::ScopedFd signalFdOwner(createSignalFd());
    const int signalFd = signalFdOwner.get();
    // Outlives the shell, whose objects may watch, time or post on it.
    const nord::core::MainLoop mainLoop;

    const auto options = nord::core::CompositorOptions::parse(argc, argv);
    if (!options)
        return 1;
    if (!options->logRules.empty())
        nord::core::setLoggingRules(options->logRules);
    nord::scene::motion::setDurationScale(options->animationDurationScale);

    auto shell = std::make_unique<nord::core::CompositorShell>(*options);
    if (!shell->init())
        return 1;

    std::unique_ptr<AuthorizationBroker> broker;

    if (options->authorizationBrokerFd >= 0) {
        broker = std::make_unique<AuthorizationBroker>(
                options->authorizationBrokerFd,
                shell.get(),
                &mainLoop.loop());

        if (!broker->start())
            return 1;
    }

    int signalWatch = 0;
    if (signalFd >= 0) {
        signalWatch = mainLoop.loop().watch(signalFd, EPOLLIN, [&](uint32_t) {
            signalfd_siginfo info;
            while (read(signalFd, &info, sizeof(info)) == sizeof(info)) {
                if (info.ssi_signo == SIGUSR1
                    || info.ssi_signo == SIGUSR2) {
                    if (!options->authorizationPreview
                        || info.ssi_uid != 0)
                        continue;

                    const bool accepted =
                            info.ssi_signo == SIGUSR1
                            ? shell->beginAuthorizationPreview()
                            : shell->endAuthorizationPreview();

                    CF_INFO(cfWayland)
                            << "Authorization preview request:"
                            << (accepted ? "accepted" : "rejected");

                    continue;
                }

                CF_INFO(cfWayland) << "Shutting down";
                shell->stop();
                mainLoop.loop().quit();
                return;
            }
        });
    } else {
        CF_WARNING(cfWayland) << "Failed to create signalfd; Ctrl-C will not shut down cleanly";
    }

    CF_INFO(cfWayland) << "nord-wayland started, WAYLAND_DISPLAY=" + shell->socketName();

    if (!shell->notifyReady())
        return 1;

    const int result = mainLoop.loop().run();
    broker.reset();
    shell.reset();

    if (signalWatch)
        mainLoop.loop().unwatch(signalWatch);
    return result;
}

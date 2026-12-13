// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <chrono>
#include <string>

#include "base/timer.h"
#include "core/scoped_fd.h"

namespace nord::input {
class XkbTracker;
}

namespace nord::session {

class SessionController;

struct AuthorizationDetails {
    std::string account;
    std::string operation;
    std::string application;
    std::string publisher;
    std::string version;
    bool preview = true;
};

// One outstanding request on a private socketpair created by the session
// launcher. Never expose this channel through the Wayland protocol.
class AuthorizationBroker
{
public:
    static constexpr auto kTimeout = std::chrono::seconds(90);

    AuthorizationBroker(ScopedFd channel, bool preview, SessionController &session,
                        const input::XkbTracker &keyboard, base::EventLoop &loop);
    ~AuthorizationBroker();
    bool start();

private:
    void receive();
    void checkDecision();
    void respond(bool accepted);
    void finish();
    void disconnect();

    ScopedFd m_channel;
    const bool m_preview;
    SessionController &m_session;
    const input::XkbTracker &m_keyboard;
    base::EventLoop &m_loop;
    base::Timer m_timeout;
    int m_watch = 0;
    int m_prepare = 0;
    bool m_pending = false;
    std::string m_response;
    ScopedFd m_credential;
    std::chrono::steady_clock::time_point m_deadline;
};

} // namespace nord::session

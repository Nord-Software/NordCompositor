// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "session/secure_container.h"

#include "base/event_loop.h"
#include "base/settings.h"
#include "base/strings.h"
#include "base/thread_pool.h"
#include "base/timer.h"
#include "base/url.h"
#include "core/main_loop.h"
#include "core/logging.h"
#include "core/preferences.h"
#include "scene/node.h"
#include "input/xkb_tracker.h"
#include "session/authorization_credential.h"
#include "ui/bitmap.h"
#include "toolkit/toolkit_host.h"
#include "ui/embedded_window.h"
#include "ui/color_provider.h"
#include "ui/control_renderer.h"
#include "ui/dialog_window.h"
#include "ui/painter.h"
#include "ui/label.h"
#include "ui/text_field.h"
#include "ui/event.h"
#include <linux/input-event-codes.h>
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string_view>
#include <sys/stat.h>

namespace nord::session {

namespace {

constexpr render::Color kShieldColor {0.0f, 0.0f, 0.0f, 1.0f};

// A lock whose first frame comes this late has no screen showing its start;
// it goes straight to its end instead.
constexpr double kLateStartMs = 250;

constexpr double kCoverFadeMs = 300;
constexpr double kPanelLiftFadeMs = 200;
constexpr double kPanelRaiseFrom = 0.92;
constexpr double kPanelLiftTo = 1.06;

constexpr double kWallpaperFadeMs = 300;

double steadyNow()
{
    return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

double easeInOut(double t)
{
    t = std::clamp(t, 0.0, 1.0);
    return t < 0.5 ? 2 * t * t : 1 - 2 * (1 - t) * (1 - t);
}

double easeOut(double t)
{
    t = std::clamp(t, 0.0, 1.0);
    return 1 - (1 - t) * (1 - t);
}

const std::string kDefaultWallpaper = "/usr/share/backgrounds/cutefishos/default.jpg";
const std::string kDefaultBackgroundColor = "#2B8ADA";

// A path, or a file: URL.
std::string wallpaperFile(const std::string &setting)
{
    return base::url::toLocalFile(setting).value_or(setting);
}

// -1 for a file that is not there.
int64_t modifiedMs(const std::string &path)
{
    struct stat info;
    if (stat(path.c_str(), &info) != 0)
        return -1;
    return int64_t(info.st_mtim.tv_sec) * 1000 + info.st_mtim.tv_nsec / 1000000;
}

// As premultiplied 0xAARRGGBB; opaque black for anything else.
uint32_t settingColor(std::string_view text)
{
    if (text.empty() || text.front() != '#')
        return 0xff000000;
    text.remove_prefix(1);
    const std::optional<uint64_t> value = base::strings::toNumber<uint64_t>(text, 16);
    if (!value || text.find_first_of("+-") != std::string_view::npos)
        return 0xff000000;
    uint32_t a = 255, r = 0, g = 0, b = 0;
    switch (text.size()) {
    case 3:
        r = ((*value >> 8) & 0xf) * 17;
        g = ((*value >> 4) & 0xf) * 17;
        b = (*value & 0xf) * 17;
        break;
    case 6:
        r = (*value >> 16) & 0xff;
        g = (*value >> 8) & 0xff;
        b = *value & 0xff;
        break;
    case 8:
        a = (*value >> 24) & 0xff;
        r = (*value >> 16) & 0xff;
        g = (*value >> 8) & 0xff;
        b = *value & 0xff;
        break;
    case 9:
        r = ((*value >> 24) & 0xfff) >> 4;
        g = ((*value >> 12) & 0xfff) >> 4;
        b = (*value & 0xfff) >> 4;
        break;
    case 12:
        r = ((*value >> 32) & 0xffff) >> 8;
        g = ((*value >> 16) & 0xffff) >> 8;
        b = (*value & 0xffff) >> 8;
        break;
    default:
        return 0xff000000;
    }
    const auto premultiply = [a](uint32_t channel) { return (channel * a + 127) / 255; };
    return a << 24 | premultiply(r) << 16 | premultiply(g) << 8 | premultiply(b);
}

// On a worker thread.
ui::Bitmap loadWallpaper(const std::string &settingsFile, const base::Size &size, double scale)
{
    const base::Settings settings(settingsFile);
    const base::Size target(std::max(1, base::roundToInt(size.width() * scale)),
                            std::max(1, base::roundToInt(size.height() * scale)));
    ui::Bitmap image;
    if (settings.intValue("Appearance/BackgroundType", 0) == 0) {
        const std::string path =
                wallpaperFile(settings.stringValue("Appearance/Wallpaper", kDefaultWallpaper));
        image = ui::Bitmap::decodeFile(path, target, ui::Bitmap::Scaling::Cover, true);
        if (image.isNull())
            return {};
        const base::Size covering =
                ui::scaledSize(image.size(), target, ui::Bitmap::Scaling::Cover);
        if (image.size() != covering)
            image = image.scaled(covering);
        image = image.copy(base::Rect((image.width() - target.width()) / 2,
                                      (image.height() - target.height()) / 2, target.width(),
                                      target.height()));
    } else {
        image = ui::Bitmap(target, ui::Bitmap::Format::Argb32Premultiplied);
        image.fill(settingColor(
                settings.stringValue("Appearance/BackgroundColor", kDefaultBackgroundColor)));
    }
    return image.converted(ui::Bitmap::Format::Rgba8888Premultiplied);
}

class WallpaperNode final : public scene::Node
{
public:
    WallpaperNode(const SecureContainer *container, const base::Size &size, double scale, bool fadesIn,
                  std::function<void()> onLoaded)
        : Node("lock-wallpaper")
        , m_container(container)
        , m_fadesIn(fadesIn)
        , m_onLoaded(std::move(onLoaded))
        , m_covered(core::mainLoop())
    {
        setGeometry(base::Rect(size));
        const SecureContainer::PictureLoader &loader = container->pictureLoader();
        const std::string picture = container->picture();
        if (loader && !picture.empty()) {
            // The desktop's decode of the same picture at the same size.
            const base::Size target(std::max(1, base::roundToInt(size.width() * scale)),
                                    std::max(1, base::roundToInt(size.height() * scale)));
            m_request = loader(picture, target, [this](const ui::Bitmap &image) {
                m_image = image;
                m_format = render::PixelFormat::Bgra8888;
                loaded();
            });
            return;
        }
        m_loader = base::ThreadPool::global().run(
                [settingsFile = container->settingsFile(), size, scale] {
                    return loadWallpaper(settingsFile, size, scale);
                },
                [this](ui::Bitmap image) {
                    m_image = std::move(image);
                    loaded();
                });
    }

    Content content() const override { return Content::Translucent; }

    bool isLoaded() const { return m_loaded; }

    const ui::Bitmap &image() const { return m_image; }

    void releaseRenderResources() override { m_texture.reset(); }

    void render(render::Renderer &renderer) const override
    {
        Node::render(renderer);
        if (m_fadeStart && fade(renderer) < 1)
            notifyChanged();
    }

protected:
    void paint(render::Renderer &renderer, const base::Rect &bounds) const override
    {
        if (m_image.isNull())
            return;
        if (!m_texture)
            m_texture = render::labelled(renderer.createTexture(m_image.size(),
                                                                m_image.constBits(), int(m_image.stride()),
                                                                m_format),
                                         "lock wallpaper");
        if (m_texture)
            renderer.drawTexture(m_texture.get(), bounds,
                                 m_container->sample(renderer).backdrop * float(fade(renderer)));
    }

private:
    void loaded()
    {
        m_loaded = true;
        // One that cannot be read leaves the wallpaper below it up.
        if (m_fadesIn && !m_image.isNull()) {
            m_fadeStart = steadyNow();
            m_covered.setSingleShot(true);
            m_covered.onTimeout = [this] { removeBelow(); };
            m_covered.start(std::chrono::milliseconds(int(kWallpaperFadeMs)));
        }
        notifyChanged();
        if (m_onLoaded)
            m_onLoaded();
    }

    double fade(const render::Renderer &renderer) const
    {
        if (!m_fadeStart)
            return 1;
        const double time = renderer.frameTime >= 0 ? renderer.frameTime : steadyNow();
        return easeInOut((time - *m_fadeStart) / kWallpaperFadeMs);
    }

    void removeBelow()
    {
        m_fadeStart.reset();
        while (!parent()->children().empty() && parent()->children().front() != this)
            parent()->removeChild(parent()->children().front());
    }

    const SecureContainer *m_container;
    const bool m_fadesIn;
    std::function<void()> m_onLoaded;
    base::Job m_loader;
    std::shared_ptr<void> m_request;
    ui::Bitmap m_image;
    render::PixelFormat m_format = render::PixelFormat::Rgba8888;
    bool m_loaded = false;
    std::optional<double> m_fadeStart;
    base::Timer m_covered;
    mutable std::unique_ptr<render::Texture> m_texture;
};

// It fades in only without a wallpaper: under one it would darken the fade.
class ShieldNode final : public scene::ColorNode
{
public:
    explicit ShieldNode(const SecureContainer *container)
        : ColorNode(kShieldColor, "shield")
        , m_container(container)
    {
    }

    void render(render::Renderer &renderer) const override
    {
        Node::render(renderer);
        const double time = renderer.frameTime >= 0 ? renderer.frameTime : steadyNow();
        if (isVisible() && !m_container->isSettled(time))
            m_container->requestAnimationFrame();
    }

protected:
    void paint(render::Renderer &renderer, const base::Rect &bounds) const override
    {
        const float backdrop = m_container->sample(renderer).backdrop;
        const bool wallpaper = std::any_of(children().begin(), children().end(), [](auto *child) {
            const auto *node = dynamic_cast<const WallpaperNode *>(child);
            return node && node->isLoaded();
        });
        const float alpha = wallpaper ? (backdrop >= 1 ? 1 : 0) : backdrop;
        if (alpha > 0 && !bounds.isEmpty())
            renderer.fillRect(bounds, {0, 0, 0, alpha});
    }

private:
    const SecureContainer *m_container;
};

// The authorization cover is opaque, unlike the animated lock wallpaper.
// Propagate that fact through just the secure scene groups, so repainting
// the password field doesn't also redraw the desktop and wallpaper.
class SecureGroup final : public scene::Node
{
public:
    using Node::Node;

    bool occludesOutput(const render::Renderer &renderer) const override
    {
        return std::any_of(children().begin(), children().end(), [&](const auto *child) {
            return child->subtreeOccludesOutput(renderer);
        });
    }
};

class AuthorizationShield final : public scene::ColorNode
{
public:
    AuthorizationShield()
        : ColorNode({0.035f, 0.065f, 0.12f, 1.0f}, "authorization-shield")
    {
    }

    bool occludesOutput(const render::Renderer &renderer) const override
    {
        const auto &viewport = renderer.outputContext().logicalViewport;
        return !viewport.isEmpty() && absoluteGeometry().contains(viewport);
    }
};

} // namespace

// Embedded controls, owned entirely by the compositor.
// No public Wayland surface or external input method.

class AuthorizationContent final : public ui::View
{
    void paint(ui::Painter &painter) override
    {
        const auto &colors = ui::ColorProvider::current();
        const auto &theme = colors.theme();
        painter.fillRoundedRect(localRect(), theme.windowRadius, theme.secondBackground);
        ui::controlRenderersFor(theme).paintDialogSurface(painter, localRect(), false, colors);
    }
};

class AuthorizationPanel final : public scene::Node
{
public:
    AuthorizationPanel(
            int width, int height, double scale,
            const AuthorizationDetails &request, const input::XkbTracker *keyboard,
            std::function<void(bool)> decision)
        : Node("protected-credential-panel")
        , m_decision(std::move(decision))
        , m_preview(request.preview)
        , m_keyboard(keyboard)
    {
        setExcludedFromCapture(true);

        toolkit::application();

        m_window = std::make_unique<ui::EmbeddedWindow>();

        auto content = std::make_unique<AuthorizationContent>();

        const double inner = width - 48;
        auto *title = content->addChild<ui::Label>(m_preview ? "Authorization preview"
                                                              : request.operation + " application");
        title->setFontSize(20);
        title->setWeight(600);
        title->setGeometry({24, 20, inner, 32});

        const std::string identity = request.account.empty() ? "Development session"
                : "Current account   " + request.account;
        auto *account = content->addChild<ui::Label>(identity);
        account->setGeometry({24, 60, inner, 24});

        const std::string description = m_preview
                ? (request.application.empty() ? "Test protected input"
                                               : request.operation + "   " + request.application)
                        + std::string("\nEnter four digits to test this prompt.")
                : "Application   " + request.application + "\nPublisher   " + request.publisher
                        + "\nVersion   " + request.version;
        auto *instructions = content->addChild<ui::Label>(description);
        instructions->setWrap(true);
        instructions->setWrapAnywhere(true);
        instructions->setGeometry({24, 92, inner, double(height - 242)});
        // Never let a clipped identifier stand in for a different application.
        m_fits = account->sizeHint().width <= inner
                && instructions->heightForWidth(inner) <= height - 242;

        m_field = content->addChild<ui::TextField>();
        m_field->setEchoMode(ui::TextField::EchoMode::Password);
        m_field->setPlaceholder(m_preview ? "Dummy input only" : "Password");
        m_field->setMaximumLength(m_preview ? 16 : 1024);
        // Keep the caret steady for the lifetime of a protected request.
        // A blink would keep repainting an otherwise idle secure scene.
        if (!m_preview) {
            constexpr auto period = std::chrono::duration_cast<std::chrono::milliseconds>(
                    AuthorizationBroker::kTimeout * 3);
            m_field->setCursorFlashTime(period.count());
        }
        m_field->setClipboardEnabled(false);
        m_field->setContextMenuEnabled(false);
        m_field->setSelectByMouse(false);

        m_field->setGeometry({
            24, double(height - 144), inner, 42
        });

        m_status = content->addChild<ui::Label>(
                m_preview ? "Preview only. Never enter your password."
                          : "Enter your administrator password to continue.");

        m_status->setGeometry({
            24, double(height - 101), inner, 28
        });

        auto *cancel = content->addChild<ui::DialogButton>("Cancel");

        cancel->setGeometry({
            24, double(height - 64), 110, 40
        });

        auto *authorize = content->addChild<ui::DialogButton>(
                m_preview ? "Test authorization" : request.operation, true);

        authorize->setGeometry({
            double(width - 204),
            double(height - 64),
            180, 40
        });

        cancel->onClicked = [this] { cancelInput(); };

        authorize->onClicked = [this] {
            submit();
        };

        m_field->onAccepted = [this] {
            submit();
        };

        m_window->setContentView(std::move(content));
        m_window->setScale(scale);
        m_window->setSize({
            double(width), double(height)
        });

        m_window->setActive(true);
        m_window->setKeyboardFocus(true);

        m_field->setFocus();

        m_texture = std::make_unique<toolkit::PanelTexture>(
                m_window.get());

        m_window->onRenderRequested = [this] {
            m_dirty = true;
            notifyChanged();
        };
    }

    ~AuthorizationPanel() override
    {
        m_window->onRenderRequested = {};
        m_field->clear();
        m_texture.reset();
        toolkit::destroyWindow(m_window);
    }

    Content content() const override
    {
        return Content::Translucent;
    }

    void releaseRenderResources() override
    {
        m_texture->releaseRenderResources();
    }

    bool fits() const { return m_fits; }
    bool sendCredential(int fd) { return !m_preview && m_password.sendTo(fd); }

    void key(uint32_t code, bool pressed)
    {
        if (m_done)
            return;
        if (code == KEY_ESC) {
            if (pressed)
                cancelInput();
            return;
        }

        ui::KeyEvent event;
        if (code == KEY_ENTER || code == KEY_KPENTER) {
            event.key = XKB_KEY_Return;
        } else if (code == KEY_TAB) {
            event.key = XKB_KEY_Tab;
        } else if (!m_preview) {
            if (!pressed || !m_keyboard || !m_field->hasFocus())
                return;
            if (code == KEY_BACKSPACE) {
                m_password.backspace();
            } else {
                const auto result = m_password.append(m_keyboard->keysym(code));
                if (result == AuthorizationCredential::Input::Overflow)
                    cancelInput();
                if (result != AuthorizationCredential::Input::Accepted)
                    return;
            }
            m_field->setText(std::string(m_password.characters(), 'x'));
            return;
        } else if (code >= KEY_1 && code <= KEY_0) {
            event.key = 'x';
            event.text = "x";
        } else if (code == KEY_BACKSPACE) {
            event.key = XKB_KEY_BackSpace;
        } else {
            return;
        }
        m_window->key(event, pressed);
    }

    void motion(const base::PointF &position)
    {
        const auto bounds = absoluteGeometry();

        const ui::PointF local{
            position.x() - bounds.x(),
            position.y() - bounds.y()
        };

        const bool inside =
                local.x >= 0 && local.y >= 0
                && local.x < bounds.width()
                && local.y < bounds.height();

        if (inside || m_pressed) {
            if (!m_inside) {
                m_window->pointerEnter(local);
                m_inside = true;
            }

            m_window->pointerMove(local);

        } else if (m_inside) {
            m_window->pointerLeave();
            m_inside = false;
        }
    }

    void button(const base::PointF &position,
                uint32_t code, bool pressed)
    {
        if (m_done || code != BTN_LEFT)
            return;

        motion(position);

        if (pressed && !m_inside)
            return;

        if (!pressed && !m_pressed)
            return;

        m_pressed = pressed;

        m_window->pointerButton(
                ui::MouseButton::Left, pressed);

        if (!pressed)
            motion(position);
    }

protected:
    void paint(render::Renderer &renderer,
               const base::Rect &bounds) const override
    {
        const bool dirty = m_dirty;
        m_dirty = false;

        if (auto *texture = m_texture->texture(renderer, dirty))
            renderer.drawTexture(texture, bounds, 1.0f);
    }

private:
    void cancelInput()
    {
        m_password.clear();
        m_field->clear();
        m_field->setFocus();
        m_status->setText("Cancelled.");
        decide(false);
    }

    void submit()
    {
        if (m_preview) {
            const bool valid = m_field->text().size() == 4;
            m_field->clear();
            m_status->setText(valid ? "Protected input test passed." : "Enter exactly four digits.");
            m_field->setFocus();
            if (!valid)
                return;
        } else if (!m_password.characters()) {
            m_status->setText("Enter your password.");
            m_field->setFocus();
            return;
        }
        decide(true);
    }

    void decide(bool submitted)
    {
        if (m_decision && !m_done) {
            m_done = true;
            m_decision(submitted);
        }
    }

    std::unique_ptr<ui::EmbeddedWindow> m_window;
    std::unique_ptr<toolkit::PanelTexture> m_texture;

    std::function<void(bool)> m_decision;
    bool m_preview;
    const input::XkbTracker *m_keyboard;
    AuthorizationCredential m_password;
    bool m_done = false;
    bool m_fits = false;

    ui::TextField *m_field = nullptr;
    ui::Label *m_status = nullptr;

    mutable bool m_dirty = true;
    bool m_inside = false;
    bool m_pressed = false;
};


std::unique_ptr<scene::Node> SecureContainer::createRoot()
{
    return std::make_unique<SecureGroup>("secure");
}

SecureContainer::SecureContainer(scene::Node *root)
    : m_settingsFile(preferencesFile("services"))
    , m_root(root)
{
    m_shield = m_root->addChild(std::make_unique<scene::Node>("lock-shield"));
    m_auth = m_root->addChild(std::make_unique<SecureGroup>("auth-ui"));
    m_root->setVisible(false);
    refreshWallpaper();
}

SecureContainer::~SecureContainer() = default;

bool SecureContainer::sendCredential(int fd)
{
    return m_authorizationPanel && m_authorizationPanel->sendCredential(fd);
}

void SecureContainer::setAuthorizationVisible(bool enabled)
{
    if (!enabled) {
        m_authorizationPanel = nullptr;
        m_request = {};
        m_keyboard = nullptr;
        m_authorizationDecision.reset();
        if (m_authorizationLayer) {
            m_auth->removeChild(m_authorizationLayer);
            m_authorizationLayer = nullptr;
        }
        return;
    }

    if (!m_authorizationLayer) {
        m_previewKeyboardReceived = false;
        m_previewPointerReceived = false;

        m_authorizationLayer = m_auth->addChild(
                std::make_unique<scene::Node>(
                        "authorization-layer"));
    }

    rebuildAuthorizationPanel();
}

void SecureContainer::recordAuthorizationInput(bool keyboard)
{
    if (!m_authorizationLayer || !m_request.preview)
        return;

    bool &received = keyboard
            ? m_previewKeyboardReceived
            : m_previewPointerReceived;

    if (received)
        return;

    received = true;

    CF_INFO(cfCompositor)
            << (keyboard
                ? "PASS: Protected keyboard input received"
                : "PASS: Protected pointer input received");

}

void SecureContainer::authorizationKey(uint32_t code, bool pressed)
{
    if (m_authorizationPanel)
        m_authorizationPanel->key(code, pressed);

    if (pressed)
        recordAuthorizationInput(true);
}

void SecureContainer::authorizationMotion(
        const base::PointF &position)
{
    if (m_authorizationPanel)
        m_authorizationPanel->motion(position);
}

void SecureContainer::authorizationButton(
        const base::PointF &position,
        uint32_t button, bool pressed)
{
    if (m_authorizationPanel)
        m_authorizationPanel->button(position, button, pressed);

    if (pressed)
        recordAuthorizationInput(false);
}

void SecureContainer::rebuildAuthorizationPanel()
{
    m_authorizationPanel = nullptr;
    m_authorizationDecision.reset();
    if (!m_authorizationLayer)
        return;

    while (!m_authorizationLayer->children().empty())
        m_authorizationLayer->removeChild(
                m_authorizationLayer->children().back());

    for (const auto &output : m_outputs) {
        auto cover = std::make_unique<AuthorizationShield>();

        cover->setGeometry(output.bounds);

        auto indicator = std::make_unique<scene::ColorNode>(
                render::Color{0.25f, 0.8f, 0.95f, 1.0f},
                "authorization-indicator");

        indicator->setGeometry(base::Rect(
                0, 0, output.bounds.width(), 6));

        cover->addChild(std::move(indicator));

        m_authorizationLayer->addChild(std::move(cover));
    }

    m_authorizationLayer->notifyChanged();

    if (m_outputs.empty() || !core::mainLoop())
        return;

    const auto primary = std::find_if(
            m_outputs.begin(), m_outputs.end(),
            [](const SecureOutput &output) {
                return output.primary;
            });

    const auto &output = primary == m_outputs.end()
            ? m_outputs.front()
            : *primary;

    const int width = std::min(m_request.preview ? 460 : 520, output.bounds.width() - 32);
    const int height = m_request.preview ? 290 : 342;

    if (width < 340 || output.bounds.height() < height + 32)
        return;

    auto panel = std::make_unique<AuthorizationPanel>(
            width, height, output.scale,
            m_request, m_keyboard,
            m_request.account.empty() ? std::function<void(bool)>{} : [this](bool submitted) {
                if (!m_authorizationDecision)
                    m_authorizationDecision = submitted;
            });
    if (!panel->fits())
        return;

    panel->setGeometry(base::Rect(
            output.bounds.x() + (output.bounds.width() - width) / 2,
            output.bounds.y() + (output.bounds.height() - height) / 2,
            width, height));

    m_authorizationPanel = panel.get();

    m_authorizationLayer->addChild(std::move(panel));
}


void SecureContainer::setBlocked(bool blocked)
{
    if (m_blocked == blocked)
        return;
    m_blocked = blocked;
    m_root->setVisible(blocked);
    if (blocked) {
        refreshWallpaper();
    } else {
        // Nothing draws the shield until the next lock, which uploads its
        // pictures again in its first frame; their decodes stay.
        m_shield->releaseRenderResources();
    }
}

void SecureContainer::setCovered(bool covered, bool animate)
{
    m_covered = covered;
    m_animating = animate;
    m_requested = steadyNow();
    m_start.reset();
    requestAnimationFrame();
}

void SecureContainer::finishTransition()
{
    if (!m_animating)
        return;
    m_animating = false;
    requestAnimationFrame();
}

int SecureContainer::transitionDuration() const
{
    return m_covered ? kCoverDurationMs : kUncoverDurationMs;
}

CoverSample SecureContainer::sample(const render::Renderer &renderer) const
{
    return sample(renderer.frameTime, renderer.framePeriod);
}

CoverSample SecureContainer::sample(double frameTime, double framePeriod) const
{
    const double time = frameTime >= 0 ? frameTime : steadyNow();
    const double duration = transitionDuration();
    if (m_animating && !m_start) {
        m_start = time - kLateStartMs > m_requested ? time - duration : time - framePeriod;
    }
    const bool over = !m_animating || time >= *m_start + duration;
    if (over)
        return m_covered ? CoverSample {} : CoverSample {0, 0, 1};

    const double elapsed = time - *m_start;
    if (m_covered) {
        const double fade = easeInOut(elapsed / kCoverFadeMs);
        const double raise = easeOut(elapsed / kCoverDurationMs);
        return {float(fade), float(fade), kPanelRaiseFrom + (1 - kPanelRaiseFrom) * raise};
    }
    const double lift = easeOut(elapsed / kUncoverDurationMs);
    return {float(1 - easeInOut(elapsed / kUncoverDurationMs)),
            float(1 - easeInOut(elapsed / kPanelLiftFadeMs)), 1 + (kPanelLiftTo - 1) * lift};
}

bool SecureContainer::isSettled(double frameTime) const
{
    if (!m_animating)
        return true;
    return m_start && frameTime >= *m_start + transitionDuration();
}

void SecureContainer::requestAnimationFrame() const
{
    for (const auto *shield : m_shieldRects)
        shield->notifyChanged();
    for (const auto *panel : m_auth->children())
        panel->notifyChanged();
}

void SecureContainer::setOutputs(const std::vector<SecureOutput> &outputs)
{
    if (m_outputs == outputs)
        return;
    m_outputs = outputs;
    rebuildShield();
    rebuildAuthorizationPanel();
}

bool SecureContainer::isWallpaperReady() const
{
    if (m_outputs.empty() || m_shieldRects.size() != m_outputs.size())
        return false;
    return std::all_of(m_shieldRects.begin(), m_shieldRects.end(), [](const scene::ColorNode *shield) {
        return std::all_of(shield->children().begin(), shield->children().end(),
                           [](const scene::Node *child) {
                               const auto *wallpaper = dynamic_cast<const WallpaperNode *>(child);
                               return !wallpaper || wallpaper->isLoaded();
                           });
    });
}

ui::Bitmap SecureContainer::wallpaperImage(const std::string &output) const
{
    for (size_t i = 0; i < m_outputs.size() && i < m_shieldRects.size(); ++i) {
        if (m_outputs[i].name != output)
            continue;
        const auto &children = m_shieldRects[i]->children();
        for (auto it = children.rbegin(); it != children.rend(); ++it) {
            const auto *wallpaper = dynamic_cast<const WallpaperNode *>(*it);
            if (wallpaper && wallpaper->isLoaded() && !wallpaper->image().isNull())
                return wallpaper->image();
        }
    }
    return {};
}

void SecureContainer::setSettingsFile(const std::string &path, bool crossfade)
{
    if (path == m_settingsFile)
        return;
    m_settingsFile = path;
    refreshWallpaper(crossfade);
}

void SecureContainer::refreshWallpaper(bool crossfade)
{
    const base::Settings settings(m_settingsFile);
    const std::string path = settings.stringValue("Appearance/Wallpaper", kDefaultWallpaper);
    const std::string file = wallpaperFile(path);
    if (base::EventLoop *loop = core::mainLoop()) {
        // The settings file and the wallpaper are replaced by rename; their
        // directories are what is watched, so the new file is followed too.
        const auto follow = [this, loop](const std::string &path, std::string &watched,
                                         base::FileWatch &watch, bool picture) {
            if (path == watched && watch.isActive())
                return;
            watched = path;
            watch = base::FileWatch::file(path, [this, picture] {
                if (m_blocked)
                    return;
                // A picture rewritten within one timestamp tick of its last
                // write keeps its modification time.
                if (picture)
                    m_wallpaperKey.clear();
                refreshWallpaper();
            }, loop);
        };
        follow(settings.path(), m_watchedSettings, m_settingsWatch, false);
        follow(file, m_watchedWallpaper, m_wallpaperWatch, true);
    }
    m_picture = settings.intValue("Appearance/BackgroundType", 0) == 0 ? file : std::string();
    const std::string key = path + '|' + settings.stringValue("Appearance/BackgroundType", "0")
            + '|' + settings.stringValue("Appearance/BackgroundColor", kDefaultBackgroundColor)
            + '|' + std::to_string(modifiedMs(file));
    if (key == m_wallpaperKey)
        return;
    m_wallpaperKey = key;
    rebuildShield(crossfade);
}

void SecureContainer::rebuildShield(bool crossfade)
{
    while (m_shieldRects.size() > m_outputs.size()) {
        m_shield->removeChild(m_shieldRects.back());
        m_shieldRects.pop_back();
    }
    while (m_shieldRects.size() < m_outputs.size()) {
        auto node = std::make_unique<ShieldNode>(this);
        m_shieldRects.push_back(
                static_cast<scene::ColorNode *>(m_shield->addChild(std::move(node))));
    }
    for (size_t i = 0; i < m_outputs.size(); ++i) {
        auto *shield = m_shieldRects[i];
        shield->setGeometry(m_outputs[i].bounds);
        bool shown = false;
        for (scene::Node *child : std::vector<scene::Node *>(shield->children())) {
            const auto *wallpaper = dynamic_cast<const WallpaperNode *>(child);
            if (crossfade && wallpaper && wallpaper->isLoaded())
                shown = true;
            else
                shield->removeChild(child);
        }
        if (core::mainLoop())
            shield->addChild(
                    std::make_unique<WallpaperNode>(this, m_outputs[i].bounds.size(),
                                                    m_outputs[i].scale, shown, [this] { wallpaperLoaded(); }));
    }
}

} // namespace cutefish::session

// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "core/compositor_shell.h"
#include "ui/nord_appearance.h"
#include "base/settings.h"
#include <filesystem>

#include <malloc.h>
#include <unistd.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <utility>

#include "accelerators/accelerator_configuration.h"
#include "accelerators/accelerator_controller.h"
#include "accelerators/accelerator_delegate.h"
#include "accelerators/accelerator_filter.h"
#include "accelerators/accelerator_service.h"
#include "accelerators/hot_corner_controller.h"
#include "accelerators/hot_corner_settings.h"
#include "backend/drm/drm_backend.h"
#include "backend/drm/drm_output.h"
#include "backend/headless/headless_backend.h"
#include "backend/input/libinput_backend.h"
#include "backend/session/libseat_session.h"
#include "base/dbus.h"
#include "base/event_loop.h"
#include "compositor/surface.h"
#include "computer_control/controller.h"
#include "computer_control/permission_consent.h"
#include "computer_control/remembered_apps.h"
#include "base/uuid.h"
#include "core/client_work.h"
#include "core/computer_control_environment.h"
#include "core/logging.h"
#include "core/main_loop.h"
#include "core/preferences.h"
#include "core/process_environment.h"
#include "decoration/overview_window_frame.h"
#include "decoration/window_visual_style.h"
#include "display/callback_native_display_delegate.h"
#include "display/display_configuration_controller.h"
#include "display/display_preferences.h"
#include "display/display_topology_coordinator.h"
#include "input/cursor_shape.h"
#include "input/drag.h"
#include "input/key_translator.h"
#include "ipc/display_config_service.h"
#include "render/egl_renderer.h"
#include "render/gl_texture.h"
#include "render/renderer.h"
#include "scene/desk_switch_node.h"
#include "scene/overview_node.h"
#include "scene/slide_out_node.h"
#include "session/session_state.h"
#include "switcher/switcher_view.h"
#include "toolkit/toolkit_host.h"
#include "ui/event.h"
#include "ui/bitmap.h"
#include "wayland/idle_inhibition.h"
#include "wayland/input_method_launcher.h"
#include "wayland/privileged_client.h"
#include "wayland/protocol_globals.h"
#include "wayland/protocols/image_capture.h"
#include "wayland/protocols/input_method.h"
#include "wayland/protocols/dmabuf_feedback_manager.h"
#include "wayland/protocols/dmabuf_scanout_policy.h"
#include "wayland/protocols/linux_dmabuf.h"
#include "wayland/protocols/linux_drm_syncobj.h"
#include "wayland/protocols/wl_output.h"
#include "wayland/protocols/wp_presentation.h"
#include "wayland/protocols/xdg_activation.h"
#include "wayland/security_delegate.h"
#include "wayland/server.h"
#include "wayland/shell_control_channel.h"
#include "wm/demo_controller.h"
#include "wm/desks/desk_preferences.h"
#include "wm/desks/desks_controller.h"
#include "wm/gestures/wm_gesture_handler.h"
#include "wm/mru_window_tracker.h"
#include "wm/overview/overview_controller.h"
#include "wm/quit_all.h"
#include "wm/activation.h"
#include "wm/toplevel_event_handler.h"
#include "wm/window.h"
#include "wm/window_cycle_controller.h"

#ifdef CUTEFISH_ENABLE_XWAYLAND
#include "xwayland/xwayland_server.h"
#endif

namespace nord::core {

namespace {
constexpr int kSwitcherPreloadDelayMs = 3000;

std::vector<std::string> withExecutables(std::vector<std::string> builtIn,
                                         const std::vector<std::string> &added)
{
    builtIn.insert(builtIn.end(), added.begin(), added.end());
    return builtIn;
}

void callAppRuntime(const std::string &method, int64_t pid)
{
    base::dbus::Connection *bus = base::dbus::Connection::session(mainLoop());
    if (!bus)
        return;
    base::dbus::Message message = bus->newMethodCall("org.cutefish.AppRuntime", "/AppRuntime",
                                                     "org.cutefish.AppRuntime", method);
    message.append(uint32_t(pid));
    bus->send(message);
}

std::string formatted(const char *format, ...) __attribute__((format(printf, 1, 2)));

std::string formatted(const char *format, ...)
{
    char line[256];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    return line;
}

double mib(uint64_t bytes)
{
    return double(bytes) / (1 << 20);
}

std::vector<std::string> memoryStats()
{
    std::vector<std::string> lines;
    const struct mallinfo2 heap = mallinfo2();
    lines.push_back(formatted("heap: arena %.1f MiB, in use %.1f MiB, free %.1f MiB, mmapped %.1f MiB, "
                              "releasable at the top %.1f MiB",
                              mib(heap.arena), mib(heap.uordblks + heap.hblkhd), mib(heap.fordblks),
                              mib(heap.hblkhd), mib(heap.keepcost)));
    const render::GlTextureUsage textures = render::GlTexture::usage();
    lines.push_back(formatted("gl textures in texels: %zu owned %.1f MiB, %zu imported %.1f MiB",
                              textures.owned.textures, mib(textures.owned.bytes), textures.imported.textures,
                              mib(textures.imported.bytes)));
    static const char *const kClasses[] = {"under 64 KiB", "under 256 KiB", "under 1 MiB", "under 4 MiB",
                                           "4 MiB or more"};
    for (size_t i = 0; i < std::size(kClasses); ++i) {
        lines.push_back(formatted("gl owned %s: %zu, %.1f MiB", kClasses[i], textures.bySize[i].textures,
                                  mib(textures.bySize[i].bytes)));
    }
    auto byLabel = textures.byLabel;
    std::sort(byLabel.begin(), byLabel.end(),
              [](const auto &a, const auto &b) { return a.second.bytes > b.second.bytes; });
    for (const auto &[label, count] : byLabel) {
        lines.push_back(formatted("gl owned by %s: %zu, %.1f MiB", label ? label : "(unlabelled)", count.textures,
                                  mib(count.bytes)));
    }
    for (const render::GlTextureUsage::Large &large : textures.large) {
        lines.push_back(formatted("gl large: %dx%d%s %.1f MiB %s", large.size.width(), large.size.height(),
                                  large.mipmapped ? " mipmapped" : "", mib(large.bytes),
                                  large.label ? large.label : "(unlabelled)"));
    }
    const ui::EmbeddedGpu::CacheUsage skia = toolkit::gpuCacheUsage();
    lines.push_back(formatted("skia: %d resources, %.1f MiB, purgeable %.1f MiB", skia.resources, mib(skia.bytes),
                              mib(skia.purgeableBytes)));
    return lines;
}

bool drawsAnything(const scene::Node &node)
{
    if (!node.isVisible() && !node.paintsWhenHidden())
        return false;
    if (node.content() != scene::Node::Content::None)
        return true;
    return std::any_of(node.children().begin(), node.children().end(),
                       [](const scene::Node *child) {
                           return drawsAnything(*child);
                       });
}
} // namespace

void CompositorShell::SecureScanoutPolicy::setRuntime(display::DisplayRuntime *runtime)
{
    m_runtime = runtime;
    if (m_runtime)
        m_runtime->setSecureScanout(m_blocked);
}

void CompositorShell::SecureScanoutPolicy::onSessionStateChanged(session::SessionState state)
{
    m_blocked = session::isSessionBlocked(state);
    if (!m_runtime)
        return;
    m_runtime->setSecureScanout(m_blocked);
    // Unlocking stays secure, so a frame the lock drew could otherwise end it.
    if (state == session::SessionState::Locking || state == session::SessionState::Unlocking)
        m_runtime->withdrawSecurePresentation();
}

void CompositorShell::IdleInhibitionPolicy::setInhibition(wayland::IdleInhibition *inhibition)
{
    m_inhibition = inhibition ? inhibition->weakPtr() : nullptr;
    if (m_inhibition)
        m_inhibition->setIgnored(m_blocked);
}

void CompositorShell::IdleInhibitionPolicy::onSessionStateChanged(session::SessionState state)
{
    m_blocked = session::isSessionBlocked(state);
    if (m_inhibition)
        m_inhibition->setIgnored(m_blocked);
}

void CompositorShell::ComputerControlPolicy::setController(
        computer_control::Controller *controller)
{
    m_controller = controller;
}

void CompositorShell::ComputerControlPolicy::onSessionStateChanged(session::SessionState state)
{
    if (m_controller && session::isSessionBlocked(state))
        m_controller->sessionBlocked();
}

CompositorShell::CompositorShell(const CompositorOptions &options)
    : m_options(options)
    , m_surfaceContainer(
              m_scene.root()->addChild(std::make_unique<scene::Node>("surfaces")))
    , m_inputMethodContainer(m_scene.root()->addChild(
              std::make_unique<scene::Node>("input-method")))
    , m_switcherContainer(m_scene.root()->addChild(
              std::make_unique<scene::Node>("switcher")))
    , m_screenTransition(static_cast<scene::ScreenTransitionNode *>(
              m_scene.root()->addChild(std::make_unique<scene::ScreenTransitionNode>())))
    , m_secureContainer(
              m_scene.root()->addChild(session::SecureContainer::createRoot()))
    , m_startupCover(static_cast<scene::ScreenTransitionNode *>(
              m_scene.root()->addChild(std::make_unique<scene::ScreenTransitionNode>())))
    , m_cursorContainer(
              m_scene.root()->addChild(std::make_unique<scene::Node>("cursor")))
    , m_compositor(m_surfaceContainer)
    , m_seat(&m_compositor)
    , m_dragIconContainer(m_cursorContainer->addChild(
              std::make_unique<scene::Node>("drag-icons")))
    , m_clientCursorContainer(m_cursorContainer->addChild(
              std::make_unique<scene::Node>("client-cursors")))
    , m_cursor(m_seat, *m_cursorContainer)
    , m_cursorPreferences(m_cursor)
    , m_inputManager(&m_seat)
    , m_windowManager(&m_compositor, &m_seat)
    , m_themePreferences(m_decorationTheme)
    , m_decorationProvider(&m_decorationTheme)
    , m_shadowProvider(&m_decorationTheme)
    , m_shadowController(&m_windowManager, &m_shadowProvider, &m_shadowDelegate)
    , m_secureScene(m_secureContainer)
    , m_sessionTeardown(&m_seat, &m_windowManager)
    , m_sessionController(&m_secureScene, &m_sessionTeardown,
                          options.login ? session::SessionState::Login
                                        : session::SessionState::Active)
    , m_screenSaver(&m_sessionController)
    , m_sleepLock(&m_sessionController)
    , m_compositorInstanceId(base::Uuid::generate().toString())
{
    m_compositor.setOutputScale(m_options.scale);
    m_compositor.setInputMethodContainer(m_inputMethodContainer);
    m_seat.setDragIconContainer(m_dragIconContainer);
    m_seat.setCursorContainer(m_clientCursorContainer);
    m_windowManager.setDisplayManager(&m_displayManager);
    m_windowManager.setFrameProvider(&m_decorationProvider);
    m_windowManager.setVisualStyle(m_decorationTheme.visualStyle());
    m_decorationTheme.addObserver(this);
    m_compositorSubscriptions.push_back(
            m_compositor.frameStarted.connect([this](double frameTimeMs) {
                if (wm::OverviewController *overview = m_windowManager.overview())
                    overview->advance(frameTimeMs);
            }));
    m_outputModel.scale = m_options.scale;

    m_overviewNode = static_cast<scene::OverviewNode *>(
            m_surfaceContainer->addChild(std::make_unique<scene::OverviewNode>()));
    m_deskSwitchNode = static_cast<scene::DeskSwitchNode *>(
            m_surfaceContainer->addChild(std::make_unique<scene::DeskSwitchNode>()));
    m_windowMoveNode = static_cast<scene::SlideOutNode *>(
            m_surfaceContainer->addChild(std::make_unique<scene::SlideOutNode>()));
    m_overviewBarNode = static_cast<scene::OverviewDeskBarNode *>(m_surfaceContainer->addChild(
            std::make_unique<scene::OverviewDeskBarNode>(m_overviewNode)));
    m_windowManager.setDeskOverlays(
            {m_overviewNode, m_deskSwitchNode, m_windowMoveNode, m_overviewBarNode});
    const auto paintText = [this](const std::string &text, int pixelSize, const render::Color &color,
                                  double density, int maxWidth) {
        decoration::TextRenderer &renderer = m_decorationTheme.textRenderer();
        const decoration::Image image = renderer.renderText(
                renderer.elideText(text, pixelSize, maxWidth), pixelSize, color,
                density);
        if (image.size().isEmpty())
            return ui::Bitmap();
        return ui::Bitmap::copyOf(image.bits(), image.size().width(), image.size().height(),
                                  size_t(image.stride()), ui::Bitmap::Format::Rgba8888Premultiplied);
    };
    m_overviewNode->setTextPainter(paintText);
    m_overviewBarNode->setTextPainter(paintText);
    m_overviewNode->setWindowFrame(decoration::overviewWindowFrame(&m_decorationTheme));
    wm::DesksController *desks = m_windowManager.desks();
    desks->setSwitchNode(m_deskSwitchNode);
    desks->setWindowMoveNode(m_windowMoveNode);
    desks->setScreenshotter([this](const std::function<void(render::Renderer &)> &paint) {
        scene::DeskSwitchNode::Frames frames;
        if (m_displayRuntime) {
            for (auto &[name, texture] : m_displayRuntime->captureOutputs(paint))
                frames.emplace(name, std::move(texture));
        }
        return frames;
    });
}

void CompositorShell::initKeyboard()
{
    const auto applyRepeat = [this] {
        input::KeyRepeatSettings settings;
        settings.enabled = m_keyboardSettings.repeatEnabled();
        settings.delay = std::chrono::milliseconds(m_keyboardSettings.repeatDelay());
        settings.interval = std::chrono::milliseconds(m_keyboardSettings.repeatInterval());
        m_seat.setKeyRepeatSettings(settings);
        if (m_acceleratorFilter)
            m_acceleratorFilter->setKeyRepeatSettings(settings);
    };
    applyRepeat();
    m_inputSubscriptions.push_back(m_keyboardSettings.repeatEnabledChanged.connect(applyRepeat));
    m_inputSubscriptions.push_back(m_keyboardSettings.repeatDelayChanged.connect(applyRepeat));
    m_inputSubscriptions.push_back(m_keyboardSettings.repeatIntervalChanged.connect(applyRepeat));

    m_keyboardSettings.setLayoutApplier([this](const std::string &name) {
        return m_seat.setKeyboardLayout(name);
    });

    if (!m_options.noDrm && !m_options.login)
        m_keyboardSettings.registerService();
}

void CompositorShell::initAccelerators()
{
    m_windowCycle = std::make_unique<wm::WindowCycleController>(
            &m_windowManager, m_windowManager.mruWindowTracker());
    m_switcherView = std::make_unique<switcher::SwitcherView>(m_switcherContainer,
                                                              &m_windowManager,
                                                              &m_decorationTheme);
    m_windowCycle->setView(m_switcherView.get());
    if (!m_options.login) {
        m_switcherView->preloadAfter(std::chrono::milliseconds(kSwitcherPreloadDelayMs));
    }
    m_acceleratorConfiguration = std::make_unique<accelerators::AcceleratorConfiguration>();
    m_acceleratorConfiguration->initialize();
    m_acceleratorDelegate = std::make_unique<accelerators::DBusAcceleratorDelegate>();

    accelerators::CommandContext context;
    context.windowManager = &m_windowManager;
    context.windowCycle = m_windowCycle.get();
    context.session = &m_sessionController;
    context.screenSaver = &m_screenSaver;
    context.delegate = m_acceleratorDelegate.get();
    context.appliance = m_options.appliance;
    m_acceleratorController = std::make_unique<accelerators::AcceleratorController>(
            m_acceleratorConfiguration.get(), context, [this] {
                return !m_seat.pressedKeys().empty();
            });
    m_acceleratorController->setUsePositionalLookup(
            accelerators::usesPositionalShortcuts(*m_seat.xkbTracker()));

    // It takes the pointer and the keys from the windows after the accelerators.
    if (!m_options.login) {
        wm::OverviewController *overview = m_windowManager.overview();
        overview->setNodes(m_overviewNode, m_overviewBarNode);
        overview->setNext(m_inputManager.eventSink());
        m_inputManager.setEventSink(overview);
    }

    m_acceleratorFilter = std::make_unique<accelerators::AcceleratorFilter>(
            m_acceleratorController.get(), m_seat.xkbTracker(), &m_windowManager,
            m_windowCycle.get(), m_inputManager.eventSink());
    m_acceleratorFilter->setKeyRepeatSettings(m_seat.keyRepeatSettings());
    m_inputManager.setEventSink(m_acceleratorFilter.get());

    m_acceleratorService = std::make_unique<accelerators::AcceleratorService>(
            m_acceleratorConfiguration.get(), m_acceleratorController.get(),
            m_seat.xkbTracker());
    m_acceleratorService->registerService();

    if (!m_options.login && !m_options.appliance) {
        m_hotCorners = std::make_unique<accelerators::HotCornerController>(
                &m_seat, [this](accelerators::AcceleratorAction action) {
                    return m_acceleratorController->performActionWithoutKey(action);
                });
        m_hotCornerSettings = std::make_unique<accelerators::HotCornerSettings>();
        m_hotCornerSettings->setModifierSource([this] {
            return m_hotCorners->heldModifiers();
        });
        m_hotCornerSettings->registerService();
        const auto applyBindings = [this] {
            for (const auto corner :
                 {accelerators::HotCorner::TopLeft, accelerators::HotCorner::TopRight,
                  accelerators::HotCorner::BottomLeft, accelerators::HotCorner::BottomRight})
                m_hotCorners->setBinding(corner, m_hotCornerSettings->binding(corner));
        };
        const auto applyOutputs = [this] {
            std::vector<base::Rect> outputs;
            for (const wm::WindowManager::OutputArea &area : m_windowManager.outputAreas())
                outputs.push_back(area.bounds);
            m_hotCorners->setOutputs(outputs);
        };
        applyBindings();
        applyOutputs();
        m_hotCornerBindings = m_hotCornerSettings->changed.connect(applyBindings);
        m_windowManagerSignals.push_back(m_windowManager.outputsChanged.connect(applyOutputs));
        m_hotCornerPointer = m_inputManager.pointerMoved.connect([this](base::PointF position) {
            m_hotCorners->onPointerMoved(position,
                                         m_inputManager.isPointerButtonHeld()
                                                 || m_seat.drag()->busy());
        });
    }

    // AppRuntime checks the process is the user's before signalling.
    m_windowManager.setTerminateProcess([](int64_t pid) {
        callAppRuntime("quitByPid", pid);
    });
    m_windowManager.setForceQuitProcess([](int64_t pid) {
        callAppRuntime("forceQuitByPid", pid);
    });

    input::KeyTranslator *translator = m_seat.keyTranslator();
    const auto focusedWindow = [this]() -> const wm::Window * {
        compositor::Surface *focus = m_seat.focusedSurface();
        return focus ? m_windowManager.windowForSurface(focus) : nullptr;
    };
    const auto bindsCommand = [this](const wm::Window *window) {
        return window && m_security && m_security->bindsCommandKey(window->processId());
    };
    translator->setTerminalProvider([focusedWindow, bindsCommand] {
        const wm::Window *window = focusedWindow();
        return window && input::isTerminal(window->applicationId()) && !bindsCommand(window);
    });
    translator->setCommandBindingProvider([focusedWindow, bindsCommand] {
        return bindsCommand(focusedWindow());
    });
    translator->setPassthroughProvider([this] {
        return m_seat.shortcutsInhibition()->isActive()
                || m_seat.pointerConstraints()->active()
                || m_acceleratorController->shouldPreventProcessingAccelerators();
    });

    const auto applyConvention = [this] {
        const input::ShortcutConvention convention = m_keyboardSettings.shortcutConvention();
        m_seat.setShortcutConvention(convention);
        m_acceleratorConfiguration->setConvention(convention);
    };
    applyConvention();
    m_inputSubscriptions.push_back(
            m_keyboardSettings.shortcutConventionChanged.connect(applyConvention));
}

void CompositorShell::updateWallpapers()
{
    if (!m_wallpaperCache)
        return;

    const auto &theme = ui::Theme::current();
    const base::Settings settings(ui::nordAppearancePath());

    const auto fallback = theme.background;

    const render::Color color {
        fallback.r / 255.0f,
        fallback.g / 255.0f,
        fallback.b / 255.0f,
        1.0f
    };

    std::string path = settings.stringValue("Wallpaper");

    // Wallpapers are installed system resources in this
    // minimal session. User-selected imports will be brokered
    // through NordOS appearance infrastructure later.

    if (!path.empty()) {
        std::error_code error;
        const auto root = std::filesystem::canonical(
            "/ApplicationSpace/NordOS/System/Resources/Wallpapers",
            error);

        if (error) {
            path.clear();
        } else {
            const auto file = std::filesystem::canonical(path, error);

            if (error ||
                !file.string().starts_with(root.string() + "/") ||
                !std::filesystem::is_regular_file(file, error)) {
                path.clear();
            } else {
                path = file.string();
            }
        }
    }

    const auto &outputs = m_compositor.outputViews();

    // Invalidate overview references before removing nodes.

    if (auto *overview = m_windowManager.overview())
        overview->setWallpaperNodes({});

    for (auto it = m_wallpapers.begin();
         it != m_wallpapers.end();) {

        const bool present = std::any_of(
            outputs.begin(), outputs.end(),
            [&](const auto &output) {
                return output.id == it->first;
            });

        if (present) {
            ++it;
            continue;
        }

        it->second.request.reset();
        m_surfaceContainer->removeChild(it->second.node);
        it = m_wallpapers.erase(it);
    }

    std::vector<const scene::Node *> nodes;
    std::vector<std::pair<std::string, base::Size>> pictures;

    for (const auto &output : outputs) {
        if (output.bounds.isEmpty())
            continue;

        auto &entry = m_wallpapers[output.id];

        if (!entry.node) {
            entry.node = static_cast<scene::WallpaperNode *>(
                m_surfaceContainer->addChild(
                    std::make_unique<scene::WallpaperNode>()));

            m_surfaceContainer->lower(entry.node);
        }

        entry.node->setGeometry(output.bounds);
        entry.node->setColor(color);

        const auto size = output.bounds.size();

        if (entry.path != path || entry.size != size) {
            entry.request.reset();
            entry.path = path;
            entry.size = size;

            if (path.empty()) {
                entry.node->setPicture({});
            } else {
                auto *node = entry.node;

                entry.request = m_wallpaperCache->load(
                    path, size,
                    [node](const ui::Bitmap &image) {
                        node->setPicture(image);
                    });
            }
        }

        nodes.push_back(entry.node);

        if (!path.empty())
            pictures.emplace_back(path, size);
    }

    m_wallpaperCache->setShown(pictures);

    if (auto *overview = m_windowManager.overview())
        overview->setWallpaperNodes(nodes);
}

void CompositorShell::clearWallpapers()
{
    m_wallpaperOutputsChanged.reset();

    if (auto *overview = m_windowManager.overview())
        overview->setWallpaperNodes({});

    for (auto &[id, entry] : m_wallpapers) {
        entry.request.reset();
        m_surfaceContainer->removeChild(entry.node);
    }

    m_wallpapers.clear();
    m_wallpaperCache.reset();
}

void CompositorShell::onThemeChanged()
{
    updateWallpapers();
    m_windowManager.setVisualStyle(m_decorationTheme.visualStyle());
    // Shadows and silhouettes are shaped at paint time, so the whole scene repaints.
    m_scene.root()->notifyChanged();
}

bool CompositorShell::beginAuthorizationPreview()
{
    return m_options.authorizationPreview
            && m_sessionController.beginAuthorization(true);
}

bool CompositorShell::endAuthorizationPreview()
{
    return m_options.authorizationPreview
            && m_sessionController.endAuthorization();
}

bool CompositorShell::init()
{
    if (m_options.login) {
        CF_CRITICAL(cfWayland) << "Nord-Wayland core does not provide a login shell";
        return false;
    }

    if (m_options.authorizationBrokerFd >= 0) {
        m_authorizationBroker = std::make_unique<session::AuthorizationBroker>(
                ScopedFd(m_options.authorizationBrokerFd), m_options.authorizationPreview,
                m_sessionController, *m_seat.xkbTracker(), *mainLoop());
        if (!m_authorizationBroker->start())
            return false;
    }

    m_sessionTeardown.setCursorReset([this] {
        m_cursor.refresh();
    });
    m_sessionController.addObserver(&m_secureScanoutPolicy);
    m_sessionController.addObserver(&m_idleInhibitionPolicy);
    m_sessionController.addObserver(&m_computerControlPolicy);
    m_screenSaver.registerService();
    if (!m_options.noDrm && !m_options.login)
        m_sleepLock.start();
    m_seat.setSessionGate(&m_sessionController);
    m_windowManager.setSessionGate(&m_sessionController);
    m_secureOutputsUpdate = m_displayManager.displaysChanged.connect([this](uint64_t, uint64_t) {
        if (m_displayManager.applied())
            m_sessionController.setDisplayConfiguration(*m_displayManager.applied());
        else
            m_sessionController.setOutputs({});
    });

    m_inputManager.setEventSink(&m_windowManager);
    m_windowManagerSignals.push_back(m_windowManager.pointerTargetsChanged.connect([this] {
        m_inputManager.synthesizeMotion();
    }));
    if (m_options.demoEnabled()) {
        m_demoController = std::make_unique<wm::DemoController>(&m_windowManager, &m_inputManager);
        m_inputManager.setEventSink(m_demoController.get());
    }
    // Before the accelerators, which read the layout once to pick the lookup.
    initKeyboard();
    initAccelerators();

    if (!m_options.login && !m_options.appliance) {
        m_gestureHandler = std::make_unique<wm::WmGestureHandler>(
                m_windowManager.desks(),
                [this] {
                    return m_seat.drag()->busy() || m_windowManager.eventHandler()->isDragging();
                },
                m_windowManager.overview());
        // A frame drawn ahead keeps the overview's first frame after idle on time.
        m_gestureHandler->setWarmUp([this] {
            m_backend->expectAnimation();
            for (const auto &output : m_backend->allOutputs())
                output->warmUp();
        });
        m_inputManager.setGestureFilter(m_gestureHandler.get());
    }
    if (!m_options.noDrm && !m_options.login && !m_options.appliance)
        m_deskPreferences = std::make_unique<wm::DeskPreferences>(m_windowManager.desks());

    m_powerButton = std::make_unique<session::PowerButton>(&m_sessionController,
                                                           m_inputManager.eventSink());
    m_inputManager.setEventSink(m_powerButton.get());
    // Elsewhere logind keeps the key and powers the machine off.
    if (!m_options.noDrm && !m_options.login)
        m_powerButton->start();

    if (!m_options.login) {
        m_windowDebugService = std::make_unique<session::WindowDebugService>(&m_windowManager);
        if (!m_options.authorizationPreview && m_options.authorizationBrokerFd < 0)
            m_windowDebugService->setInput(&m_inputManager);
        if (!m_options.noDrm)
            m_windowDebugService->setInputGate("/etc/cutefish/window-debug-input");
        m_windowDebugService->setOutputStats([this] {
            std::vector<std::string> lines;
            if (m_backend) {
                for (const auto &output : m_backend->allOutputs())
                    lines.push_back(output->statsLine());
            }
            return lines;
        });
        m_windowDebugService->setMemoryStats([this] { return memoryStats(); });
        if (!m_windowDebugService->registerService())
            CF_WARNING(cfWayland) << "The window debug service is unavailable";
    }

    if (m_options.noDrm) {
        m_windowManager.setOutputBounds(base::Rect(backend::HeadlessBackend::outputSize()));
        m_scene.setSize(backend::HeadlessBackend::outputSize());
        m_sessionController.setOutputs(
                {{"headless", base::Rect(backend::HeadlessBackend::outputSize())}});
    }

    if (m_options.wmDemoScript)
        m_demoController->startScript();

    if (!initWayland())
        return false;

    if (m_options.shellClientFd >= 0) {
        if (!m_globals->privileged()->adoptShellConnection(
                m_options.shellClientFd))
            return false;
    }

    initXwayland();

    if (!m_options.shellControlSocket.empty()) {
        m_shellControl = std::make_unique<wayland::ShellControlChannel>();
        m_shellControl->connectionReceived = [this](int fd) {
            m_globals->privileged()->adoptShellConnection(fd);
        };
        if (!m_shellControl->listen(m_options.shellControlSocket))
            CF_WARNING(cfWayland) << "Continuing without a trusted shell channel";
    }

    m_sceneSync.setSingleShot(true);
    m_sceneSync.onTimeout = [this] { syncSceneToClients(); };
    m_compositorSubscriptions.push_back(m_compositor.repaintNeeded.connect([this](bool) {
        scheduleSceneSync();
    }));
    m_scene.root()->setChangeCallback([this] { scheduleSceneSync(); });

    if (m_options.noDrm) {
        if (!initHeadless())
            return false;
    } else {
        // Nothing goes on the cursor plane until the display layout has its real scale.
        m_cursorHeld = true;
        m_cursor.setHeld(true);
        if (!initDrm())
            return false;
        // After initDrm(), which can wait long for the seat; the displays settle only after it.
        m_cursorRelease.setSingleShot(true);
        m_cursorRelease.onTimeout = [this] {
            releaseCursor();
        };
        m_cursorRelease.start(std::chrono::seconds(2));
    }

    if (!initDisplay())
        return false;

    m_wallpaperCache = std::make_unique<shell::WallpaperCache>();

    m_wallpaperOutputsChanged =
        m_compositor.outputViewsChanged.connect([this] {
            updateWallpapers();
        });

    updateWallpapers();

    return true;
}

bool CompositorShell::initWayland()
{
    m_server = std::make_unique<wayland::Server>();
    if (!m_server->display())
        return false;

    m_security = std::make_unique<wayland::ExecutableSecurityDelegate>(
            withExecutables({"/usr/bin/cutefish-services"}, m_options.clipboardClients),
            captureExecutables(m_options),
            std::vector<std::string> {"/usr/bin/cutefish-services",
                                      "/usr/bin/cutefish-polkit-agent"},
            !m_options.noDrm,
            std::vector<std::string>{},
            withExecutables({"/usr/bin/reef"}, m_options.windowPlacementClients));

    wayland::ProtocolGlobals::Dependencies dependencies;
    dependencies.server = m_server.get();
    dependencies.compositor = &m_compositor;
    dependencies.seat = &m_seat;
    dependencies.inputManager = &m_inputManager;
    dependencies.windowManager = &m_windowManager;
    dependencies.shadowController = &m_shadowController;
    dependencies.inputMethodPopupLayer = m_inputMethodContainer;
    dependencies.security = m_security.get();
    dependencies.computerControl = m_computerControl.get();
    dependencies.launchInputMethod =
            !m_options.inputMethodId.empty() || (!m_options.noDrm && !m_options.login);
    dependencies.inputMethodOverride = m_options.inputMethodId;
    // Installs the privileged registry filter, which must be in place before the socket exists.
    m_globals = std::make_unique<wayland::ProtocolGlobals>(dependencies);

    if (!m_server->addSocket(m_options.socketName))
        return false;

    if (!m_server->start())
        return false;

    if (!m_globals->initialize())
        return false;
    m_idleInhibitionPolicy.setInhibition(m_globals->idleInhibition());

    // The counter goes before the service when the shell tears down.
    if (!m_options.noDrm && !m_options.login) {
        const auto inhibition = m_globals->idleInhibition()->weakPtr();
        m_screenSaver.setInhibition(
                [inhibition] {
                    if (inhibition)
                        inhibition->acquire();
                },
                [inhibition] {
                    if (inhibition)
                        inhibition->release();
                });
    }

    auto *imageCapture = m_globals->imageCapture();
    imageCapture->setCaptureAllowed([this] {
        return m_sessionController.allowsCapture();
    });
    m_seat.addObserver(this);
    m_sessionTeardown.setCaptureAbort([imageCapture] {
        imageCapture->failPending();
    });
    m_sessionTeardown.setWindowCycle(m_windowCycle.get());
    m_compositorSubscriptions.push_back(m_compositor.outputDrawn.connect(
            [imageCapture](uint64_t generation, uint64_t aimedNs) {
                imageCapture->drawn(generation, aimedNs);
            }));
    m_compositorSubscriptions.push_back(m_compositor.outputPresented.connect(
            [imageCapture](uint64_t generation, uint64_t timeNs) {
                imageCapture->presented(generation, timeNs);
            }));
    m_compositorSubscriptions.push_back(m_compositor.outputDiscarded.connect(
            [imageCapture](uint64_t generation) {
                imageCapture->discarded(generation);
            }));
    m_compositorSubscriptions.push_back(m_compositor.outputRendered.connect(
                     [this, imageCapture](render::Renderer &renderer) {
                         wayland::ImageCaptureManager::Painters painters;
                         painters.root = m_scene.root();
                         painters.cursors = [this, &renderer] {
                             m_clientCursorContainer->render(renderer);
                             m_cursor.paintForCapture(renderer);
                         };
                         painters.scene = [this, &renderer, &painters](bool cursors) {
                             renderer.clear(m_scene.background());
                             // The capture interface stays out of what it captures.
                             m_surfaceContainer->renderForCapture(renderer);
                             m_inputMethodContainer->render(renderer);
                             m_switcherContainer->render(renderer);
                             m_dragIconContainer->render(renderer);
                             if (cursors)
                                 painters.cursors();
                         };
                         painters.cursorBounds = [this] {
                             return m_cursor.captureBounds().toEnclosingRect();
                         };
                         painters.composited = [this] {
                             using Composited = wayland::ImageCaptureManager::Composited;
                             // On the output, but never in a capture.
                             if (drawsAnything(*m_screenTransition)
                                 || drawsAnything(*m_secureContainer)
                                 || drawsAnything(*m_startupCover))
                                 return Composited::Unusable;
                             for (const scene::Node *child : m_surfaceContainer->children()) {
                                 if (child->isExcludedFromCapture() && drawsAnything(*child))
                                     return Composited::Unusable;
                             }
                             // A software or client cursor; a hardware one is on its own plane.
                             const auto &cursors = m_cursorContainer->children();
                             const bool cursor = std::any_of(
                                     cursors.begin(), cursors.end(),
                                     [this](const scene::Node *child) {
                                         return child != m_dragIconContainer
                                                 && drawsAnything(*child);
                                     });
                             return cursor ? Composited::WithCursor : Composited::WithoutCursor;
                         };
                         imageCapture->renderPending(renderer, painters);
                     }));

    return true;
}

void CompositorShell::initXwayland()
{
#ifdef CUTEFISH_ENABLE_XWAYLAND
    m_xwayland = std::make_unique<xwayland::XwaylandServer>(
            m_server->display(), m_globals->privileged(), &m_windowManager);
    // Xwayland starts on demand, so the input method runs without X11 until it does.
    m_xwayland->ready = [this] {
        m_globals->startInputMethod();
    };
    m_xwayland->started = [this] {
        m_globals->setInputMethodX11Display(m_xwayland->display(), m_xwayland->authority());
    };
    m_xwayland->failure = [this](const std::string &) {
        m_globals->startInputMethod();
    };
    m_xwayland->setCursorTheme(m_cursor.theme(), m_cursor.size());
    m_cursor.themeChanged = [this] {
        if (m_xwayland)
            m_xwayland->setCursorTheme(m_cursor.theme(), m_cursor.size());
    };
    if (m_options.xwayland) {
        // The saved configuration may already be applied: render at the largest scale.
        double scale = 0;
        if (const auto &applied = m_displayManager.applied()) {
            for (const auto &logical : applied->logicalDisplays)
                scale = std::max(scale, logical.scale.value());
        }
        if (scale <= 0)
            scale = m_compositor.outputScale().value();
        m_xwayland->setScale(scale);
        xwayland::XwaylandServer::Options options;
        options.software = m_options.xwaylandSoftware;
        options.readinessFile = m_options.xwaylandReadyFile;
        options.lazy = true;
        m_xwayland->start(options);
    } else {
        m_globals->startInputMethod();
    }
#else
    m_globals->startInputMethod();
#endif
}

std::vector<compositor::Output *> CompositorShell::outputModels() const
{
    std::vector<compositor::Output *> result;
    if (m_backend && m_backend->allOutputs().empty())
        return result;
    result.push_back(const_cast<compositor::Output *>(&m_outputModel));
    for (const auto &output : m_additionalOutputModels)
        result.push_back(output.get());
    return result;
}

void CompositorShell::publishDisplayState()
{
    display::DisplayRuntime::initialize(m_displayManager, m_backend.get(), outputModels(),
                                        m_compositorInstanceId, m_compositor,
                                        m_inputManager);
    if (!std::exchange(m_cursorProbed, true))
        probeCursor();
}

// The first probe sees the cursor the previous DRM master left, before this
// compositor has touched the plane.
void CompositorShell::probeCursor()
{
    if (!m_backend)
        return;
    const auto models = outputModels();
    const auto outputs = m_backend->allOutputs();
    for (size_t index = 0; index < models.size() && index < outputs.size(); ++index) {
        if (const auto topLeft = outputs.at(index)->probedCursor()) {
            m_probedCursor = ProbedCursor {display::DisplayId(models.at(index)->displayId),
                                           *topLeft};
            return;
        }
    }
}

void CompositorShell::releaseCursor()
{
    if (!std::exchange(m_cursorHeld, false))
        return;
    m_cursorRelease.stop();
    const auto mapping = m_probedCursor ? m_displayManager.mappingFor(m_probedCursor->destination)
                                        : std::nullopt;
    if (mapping) {
        // In native pixels: a logical hotspot is rounded and would move the image.
        const base::Point native = m_probedCursor->topLeft + m_cursor.deviceHotspot();
        const base::Rect &content = mapping->nativeContent;
        const base::PointF pointer(std::clamp(native.x(), content.x(), content.right() - 1),
                                   std::clamp(native.y(), content.y(), content.bottom() - 1));
        if (const auto position = mapping->transform().nativeToLogical(pointer))
            m_inputManager.warpPointer(*position);
    }
    m_cursor.setHeld(false);
}

void CompositorShell::applyScale()
{
    m_updatingOutput = true;
    int x = 0;
    base::Rect desktop;
    for (auto *model : outputModels()) {
        model->scale = m_compositor.outputScale();
        model->renderScale = model->scale.value();
        model->nativeContentRect = base::Rect(base::Point(), model->pixelSize);
        model->position = base::Point(x, 0);
        desktop = desktop.united(base::Rect(model->position, model->logicalSize()));
        x += model->logicalSize().width();
    }
    m_scene.setSize(desktop.size());
    m_windowManager.setOutputBounds(desktop);
    m_inputManager.setDeviceScale(m_outputModel.scale.value());
    m_inputManager.setDeviceBounds(m_outputModel.pixelSize);
    m_cursor.setScale(m_outputModel.scale.value());
    if (m_backend && m_backend->renderer())
        m_backend->renderer()->setRasterScale(m_outputModel.scale.value());
#ifdef CUTEFISH_ENABLE_XWAYLAND
    // Before the outputs are re-sent: Xwayland sizes its screen from them.
    if (m_xwayland)
        m_xwayland->setScale(m_outputModel.scale.value());
#endif
    const auto models = outputModels();
    for (int index = 0; index < models.size() && index < int(m_outputGlobals.size()); ++index)
        wayland::updateOutputGlobal(m_outputGlobals[index], models.at(index));
    publishDisplayState();
    m_updatingOutput = false;
    for (auto *global : m_outputGlobals)
        wayland::updateOutputMembership(global);
}

void CompositorShell::scheduleSceneSync()
{
    if (!m_sceneSync.isActive())
        m_sceneSync.start();
}

void CompositorShell::syncSceneToClients()
{
    // A surface can only change outputs or preferred scale by moving.
    const auto moved = m_compositor.takeMovedSurfaces();
    for (const auto &token : moved) {
        if (*token)
            (*token)->notifyOutputScaleChanged();
    }
    if (!m_updatingOutput && !moved.empty()) {
        for (auto *global : m_outputGlobals)
            wayland::updateOutputMembership(global, moved);
    }
    if (m_globals)
        m_globals->sceneChanged();
}

bool CompositorShell::initHeadless()
{
    m_headless =
            std::make_unique<backend::HeadlessBackend>(&m_compositor, m_options.headlessOutputs);
    m_backendSubscriptions.push_back(m_headless->aboutToPresent.connect([this] {
        m_sessionController.notifyFramePresented();
    }));
    m_additionalOutputModels = m_headless->createOutputs(&m_outputModel);
    m_headless->startClock();

    for (auto *model : outputModels()) {
        auto *global = wayland::createOutputGlobal(m_server->display(), model);
        if (!global)
            return false;
        m_outputGlobals.push_back(global);
    }
    m_outputGlobal = m_outputGlobals.front();
    applyScale();
    return true;
}

bool CompositorShell::initDrm()
{
    m_session = backend::LibseatSession::create();
    if (!m_session)
        return false;

    m_backend = std::make_unique<backend::DrmBackend>(m_session.get());
    if (!m_backend->open(m_options.drmDevice))
        return false;
    if (!m_backend->createOutputs())
        return false;
    if (!m_backend->initRenderer() || !m_backend->refreshDevices())
        return false;

    // linux-dmabuf can only be advertised once the renderer exists: what it
    // advertises is exactly what this EGL/GBM stack can import.
    m_compositor.setDmaBufDevice(m_backend->renderer());
    m_globals->imageCapture()->setRenderer(m_backend->renderer());
    m_dmabufGlobal = wayland::LinuxDmabufGlobal::create(m_server->display(), &m_compositor,
                                                        m_backend->renderer());
    if (!m_dmabufGlobal) {
        CF_WARNING(cfWayland) << "linux-dmabuf is unavailable on this device";
    } else {
        auto *feedback = m_dmabufGlobal->feedbackManager();
        feedback->setScanoutFormats([this]() -> wayland::ScanoutFormats {
            if (auto *output = m_backend->primaryOutput())
                return output->primaryPlaneFormats();
            return {};
        });
        m_scanoutPolicy = std::make_unique<wayland::DmaBufScanoutPolicy>(feedback, &m_windowManager);
        m_scanoutTranchesUpdate = m_displayManager.displaysChanged.connect(
                [feedback](uint64_t, uint64_t) { feedback->refreshScanoutTranches(); });
    }

    m_syncobjGlobal = wayland::createLinuxDrmSyncobjGlobal(m_server->display(), m_backend->fd());
    if (!m_syncobjGlobal)
        CF_WARNING(cfWayland) << "Explicit synchronization is unavailable on this device";

    const auto populateOutputModel = [](auto *output, auto *model) {
        model->pixelSize = output->size();
        model->physicalSizeMm = output->physicalSizeMm();
        model->subpixel = output->subpixel();
        model->name = output->publicName();
        model->model = output->name();
        model->refreshMilliHz = base::roundToInt(output->refreshRate() * 1000);
    };
    if (auto *output = m_backend->primaryOutput())
        populateOutputModel(output, &m_outputModel);
    for (size_t index = 1; index < m_backend->allOutputs().size(); ++index) {
        auto model = std::make_unique<compositor::Output>();
        model->scale = m_options.scale;
        populateOutputModel(m_backend->allOutputs()[index], model.get());
        m_additionalOutputModels.push_back(std::move(model));
    }
    m_outputGlobals.resize(m_backend->allOutputs().size(), nullptr);
    applyScale();
    m_cursorRouter = std::make_unique<cursor::OutputCursorRouter>();
    if (m_backend->hasMonotonicPresentationClock())
        wayland::createPresentationGlobal(m_server->display());
    m_scene.root()->setChangeCallback([this] {
        scheduleSceneSync();
        // A client's commits are its own frames, except while the user drags
        // its window: a resize is drawn by the client.
        const bool compositorChange = !core::ClientWorkScope::active()
                || m_windowManager.eventHandler()->isDragging();
        for (const auto &output : m_backend->allOutputs()) {
            if (compositorChange)
                output->noteCompositorChange();
            output->scheduleFrame(backend::DrmOutput::Reason::Scene);
        }
    });

    m_inputBackend = backend::LibinputBackend::create(m_session.get(), &m_inputManager);
    if (!m_inputBackend)
        CF_WARNING(cfInput) << "Continuing without input devices";

    m_backendSubscriptions.push_back(m_session->activeChanged.connect([this](bool active) {
        CF_INFO(base::LogCategory::defaultCategory()) << "Compositor seat active" << active;
        for (const auto &output : m_backend->allOutputs())
            output->reportStats();
        if (!active) {
            m_seat.drag()->cancel();
            m_scene.retireClosing();
        }
        if (m_inputBackend)
            m_inputBackend->setActive(active);
    }));
    return true;
}

bool CompositorShell::initDisplay()
{
    if (!m_displayManager.hardware() || !m_displayManager.applied())
        return true;

    m_displayRuntime = std::make_unique<display::DisplayRuntime>(
            m_displayManager, m_backend.get(), outputModels(), m_outputGlobals, m_outputGlobal,
            m_server->display(), m_compositor, m_inputManager, m_windowManager, m_scene, m_cursor,
            m_cursorRouter.get(), m_updatingOutput);
    m_displayRuntime->carryOverWhileSecure = m_options.login;
    m_displayRuntime->setStartupCover(
            m_startupCover,
            {m_surfaceContainer, m_inputMethodContainer, m_switcherContainer, m_screenTransition,
             m_secureContainer},
            [] { return true; });
#ifdef CUTEFISH_ENABLE_XWAYLAND
    m_displayRuntime->maximumScaleChanged = [this](double scale) {
        if (m_xwayland)
            m_xwayland->setScale(scale);
    };
#endif
    m_displayRuntime->backgroundReady = [] { return true; };
    m_displayRuntime->lockRequested = [this] {
        m_sessionController.requestLock();
        m_secureScene.finishTransition();
    };
    m_displayRuntime->capturePending = [this](const std::string &output) {
        return m_globals->imageCapture()->hasPending(output);
    };
    m_displayRuntime->securelyPresented = [this](const std::string &name) {
        m_sessionController.notifyOutputPresented(name);
    };
    m_displayRuntime->secureContentSettled = [this](double frameTime) {
        return m_secureScene.isSettled(frameTime);
    };
    m_secureScanoutPolicy.setRuntime(m_displayRuntime.get());
    m_displayRuntime->setScreenTransition(m_screenTransition,
                                          {m_surfaceContainer, m_inputMethodContainer,
                                           m_switcherContainer});

    m_displayDelegate = std::make_unique<display::CallbackNativeDisplayDelegate>(
            *m_displayManager.hardware(),
            [runtime = m_displayRuntime.get()](const auto &configuration, auto mode) {
                return runtime->configure(configuration, mode);
            },
            [runtime = m_displayRuntime.get()](const auto &displays, auto state) {
                return runtime->setPower(displays, state);
            });
    m_displayController = std::make_unique<display::DisplayConfigurationController>(
            &m_displayManager, m_displayDelegate.get());

    if (m_backend) {
        m_topologyCoordinator = std::make_unique<display::DisplayTopologyCoordinator>(
                &m_displayManager, m_displayDelegate.get(), m_displayController.get(), [this] {
                    return m_displayRuntime->reprobe();
                });
        m_backendSubscriptions.push_back(m_backend->outputsInvalidated.connect([this] {
            m_topologyCoordinator->invalidate();
        }));
        m_backendSubscriptions.push_back(
                m_topologyCoordinator->reconciled.connect([this](bool succeeded) {
                    releaseCursor();
                    if (!succeeded)
                        CF_WARNING(cfWayland) << "Display topology recovery failed; waiting for "
                                                "another hardware event or seat activation";
                }));
        m_topologyCoordinator->start();
    } else {
        display::DisplayPreferences preferences;
        auto restored = preferences.restore(*m_displayManager.hardware(),
                                            m_displayManager.applied()->revision);
        if (restored)
            m_displayController->apply(*restored, "internal", 0);
    }

    m_nightLight = std::make_unique<display::NightLight>(
            [this](const render::ColorTransform &transform) {
                m_displayRuntime->setColorTransform(transform);
            });
    m_displayService = std::make_unique<display::ipc::DisplayConfigService>(
            &m_displayManager, m_displayController.get(),
            base::dbus::Connection::session(core::mainLoop()), [this] {
                return !m_session || m_session->isActive();
            });
    m_displayService->setNightLightHandler(
            [this](double strength, std::chrono::milliseconds duration) {
                m_nightLight->animateTo(strength, duration);
            });
    if (!m_displayService->registerService(m_options.displayConfigService))
        CF_WARNING(cfWayland) << "Native display configuration D-Bus service is unavailable";
    return true;
}

void CompositorShell::stop()
{
    if (m_server)
        m_server->stop();
}

std::string CompositorShell::socketName() const
{
    return m_server ? m_server->socketName() : std::string();
}

bool CompositorShell::notifyReady()
{
    if (m_options.readyFd < 0)
        return true;
    if (write(m_options.readyFd, "R", 1) != 1) {
        CF_CRITICAL(cfWayland) << "Cannot notify session that the compositor is ready";
        return false;
    }
    close(m_options.readyFd);
    return true;
}

CompositorShell::~CompositorShell()
{
    m_authorizationBroker.reset();
    m_decorationTheme.removeObserver(this);
    clearWallpapers();
    m_seat.removeObserver(this);
    // Input stops before the clients do: a pointer or keyboard must not be
    // dispatched to while its client is being torn down.
    m_inputBackend.reset();
    m_topologyCoordinator.reset();
    m_displayService.reset();
    m_nightLight.reset();
    m_displayController.reset();
    m_displayDelegate.reset();
    m_inputManager.setEventSink(nullptr);
    m_windowDebugService.reset();
    m_powerButton.reset();
    m_acceleratorService.reset();
    m_acceleratorFilter.reset();
    m_acceleratorController.reset();
    // With input stopped, so what the agent holds is left to the seat's teardown.
    m_computerControlPolicy.setController(nullptr);
    m_computerControlDrawn.reset();
    m_computerControl.reset();
    if (m_windowCycle)
        m_windowCycle->setView(nullptr);
    m_switcherView.reset();
    // Its windows' input client goes before the seat shuts down, and their
    // textures before the renderer.
    m_secureScene.setPictureLoader({});
    m_windowCycle.reset();
    m_inputManager.setGestureFilter(nullptr);
    m_gestureHandler.reset();
    m_deskPreferences.reset();
    m_seat.shutdown();

    // Clients go first: their surfaces own GL textures that need the context.
    if (m_syncobjGlobal)
        wl_global_destroy(m_syncobjGlobal);
    m_scanoutTranchesUpdate.reset();
    m_scanoutPolicy.reset();
    m_dmabufGlobal.reset();
#ifdef CUTEFISH_ENABLE_XWAYLAND
    m_xwayland.reset();
#endif
    if (m_globals && m_globals->inputMethodLauncher())
        m_globals->inputMethodLauncher()->setCommand({});
    if (m_server)
        wl_display_destroy_clients(m_server->display());
    if (m_globals)
        m_globals->shutdown();
    m_outputGlobal = nullptr;
    m_scene.root()->setChangeCallback({});
    // ProtocolGlobals is declared after m_server, so it outlives the server.
    m_server.reset();
    m_outputGlobals.clear();
    // Runtime-owned output models must outlive their Wayland resources.
    m_displayRuntime.reset();

    // Tear down the display before the renderer and the session that own it.
    if (m_backend && m_backend->primaryOutput())
        m_backend->primaryOutput()->reportStats();
    // The cursor plane belongs to the output; give it back before the backend
    // that owns it goes away.
    m_cursor.setSink(nullptr);
    m_cursorRouter.reset();
    m_scene.root()->setChangeCallback({});
    m_scene.root()->releaseRenderResources();
    // Outside the scene, so released by hand: a texture outliving the backend
    // keeps its EGL display up while the GBM device under it is destroyed.
    m_decorationTheme.clearTextures();
    m_backend.reset();
    m_session.reset();
}

void CompositorShell::onCursorChanged()
{
    if (m_globals && m_globals->imageCapture())
        m_globals->imageCapture()->cursorChanged();
}

void CompositorShell::onCursorPositionChanged()
{
    onCursorChanged();
}

void CompositorShell::onKeyboardLayoutUpdated()
{
    if (m_acceleratorController) {
        m_acceleratorController->setUsePositionalLookup(
                accelerators::usesPositionalShortcuts(*m_seat.xkbTracker()));
    }
}

} // namespace cutefish::core

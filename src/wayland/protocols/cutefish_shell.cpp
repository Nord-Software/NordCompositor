// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wayland/protocols/cutefish_shell.h"

#include <cutefish-shell-v1-server-protocol.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <optional>

#include "base/strings.h"
#include "compositor/surface.h"
#include "compositor/surface_observer.h"
#include "core/logging.h"
#include "display/display_manager.h"
#include "wayland/privileged_client.h"
#include "wayland/server_util.h"
#include "wm/activation.h"
#include "wm/mru_window_tracker.h"
#include "wm/window.h"
#include "wm/window_observer.h"
#include "wm/window_manager.h"
#include "wm/window_state.h"

namespace nord::wayland {

namespace {

using nord::wm::FocusPolicy;
using nord::wm::ShellWindowMetadata;
using nord::wm::WindowRole;

std::optional<WindowRole> roleFromWayland(uint32_t role)
{
    switch (role) {
    case CUTEFISH_SHELL_SURFACE_V1_ROLE_DESKTOP:
        return WindowRole::Desktop;
    case CUTEFISH_SHELL_SURFACE_V1_ROLE_DOCK:
        return WindowRole::Dock;
    default:
        return std::nullopt;
    }
}

// Owns no window and no surface: the window manager outlives a client restart.
class CutefishShellSurface
    : public compositor::SurfaceObserver
    , public wm::WindowObserver
{
public:
    CutefishShellSurface(wm::WindowManager* manager, compositor::Surface* surface,
                         wl_resource* resource)
        : m_manager(manager)
        , m_surface(surface)
        , m_resource(resource)
    {
        m_surface->addSurfaceObserver(this);
        m_outputsChanged = m_manager->outputsChanged.connect([this] {
            placeOnOutput();
            updateDockReservation();
            sendWorkArea();
        });
        m_zonesChanged = m_manager->exclusiveZonesChanged.connect([this] { sendWorkArea(); });

        m_windowAdded = m_manager->windowAdded.connect(
            [this](wm::Window* window) {
                if (window->rootSurface() != m_surface)
                    return;

                observeWindow(window);
                updateDockReservation();
            });

        m_windowRemoved = m_manager->windowRemoved.connect(
            [this](wm::Window* window) {
                if (window != m_window)
                    return;

                observeWindow(nullptr);
                m_manager->clearExclusiveZone(this);
            });
    }

    ~CutefishShellSurface() override
    {
        // The resource is going: nothing is sent on it any more.
        m_outputsChanged.reset();
        m_zonesChanged.reset();
        m_resource = nullptr;
        m_windowAdded.reset();
        m_windowRemoved.reset();

        observeWindow(nullptr);
        m_manager->clearExclusiveZone(this);

        if (m_surface) {
            m_surface->removeSurfaceObserver(this);
            // Only the stored metadata is dropped: a client may recreate this object with its
            // wl_surface, and the mapped window keeps its role.
            m_manager->clearShellMetadata(m_surface);
        }
    }

    compositor::Surface* surface() const { return m_surface; }

    void setRole(WindowRole role)
    {
        m_metadata.role = role;

        if (role == WindowRole::Dock)
            m_metadata.focusPolicy = FocusPolicy::NoFocus;

        placeOnOutput();
        apply();
        sendWorkArea();
    }

    void setFocusPolicy(FocusPolicy policy)
    {
        m_metadata.focusPolicy =
            m_metadata.role == WindowRole::Dock
                ? FocusPolicy::NoFocus
                : policy;

        apply();
    }

    bool setOutput(const std::string& name)
    {
        auto* displays = m_manager->displayManager();
        if (!displays || !displays->applied())
            return false;
        const auto& logical = displays->applied()->logicalDisplays;
        if (std::none_of(logical.begin(), logical.end(), [&](const auto& output) {
                return output.waylandName == name;
            })) {
            return false;
        }
        m_metadata.outputName = name;
        placeOnOutput();
        apply();
        sendWorkArea();
        return true;
    }

    bool setDockLayout(uint32_t reservedWidth,
                       uint32_t surfaceWidth,
                       uint32_t expanded)
    {
        if (m_metadata.role != WindowRole::Dock
            || reservedWidth == 0
            || surfaceWidth < reservedWidth
            || surfaceWidth > uint32_t(
                std::numeric_limits<int>::max())
            || expanded > 1
            || (!expanded && surfaceWidth != reservedWidth))
            return false;

        const bool wasExpanded = m_dockExpanded;

        if (expanded && !wasExpanded) {
            auto* active =
                m_manager->activation()->activeWindow();

            m_previousActiveId =
                active && active != m_window
                    ? active->id()
                    : 0;
        }

        m_reservedWidth = int(reservedWidth);
        m_dockExpanded = expanded != 0;

        m_metadata.focusPolicy = m_dockExpanded
            ? FocusPolicy::Normal
            : FocusPolicy::NoFocus;

        apply();


        if (m_window) {
            auto* activation = m_manager->activation();

            if (m_dockExpanded && !wasExpanded) {
                activation->activate(m_window);
            } else if (!m_dockExpanded && wasExpanded) {
                if (activation->activeWindow() == m_window) {
                    auto* previous =
                        m_manager->windowById(m_previousActiveId);

                    if (previous
                        && activation->canActivate(previous)) {
                        activation->activate(previous);
                    } else {
                        activation->deactivate(m_window);
                    }
                }

                m_previousActiveId = 0;
            }
        }

        return true;
    }

    void activate()
    {
        if (!m_surface)
            return;
        wm::Window* window = m_manager->windowForSurface(m_surface);
        if (!window || window->rootSurface() != m_surface)
            return;
        m_manager->activation()->activate(window);
    }

    void onSurfaceDestroying(compositor::Surface* surface) override
    {
        if (surface != m_surface)
            return;
        observeWindow(nullptr);
        m_manager->clearExclusiveZone(this);
        m_manager->clearShellMetadata(m_surface);
        m_surface = nullptr;
    }

    void onWindowBoundsChanged(
        wm::Window* window,
        const base::Rect& oldBounds) override
    {
        if (window == m_window
            && window->bounds().width() != oldBounds.width())
            updateDockReservation();
    }

    void onWindowDestroying(wm::Window* window) override
    {
        if (window == m_window) {
            m_window = nullptr;
            m_manager->clearExclusiveZone(this);
        }
    }

private:
    void observeWindow(wm::Window* window)
    {
        if (m_window == window)
            return;

        if (m_window)
            m_window->removeObserver(this);

        m_window = window;

        if (m_window)
            m_window->addObserver(this);
    }

    void updateDockReservation()
    {
        if (!m_surface || !m_window
            || m_metadata.role != WindowRole::Dock) {
            m_manager->clearExclusiveZone(this);
            return;
        }

        for (const auto& output : m_manager->outputAreas()) {
            const bool selected =
                m_metadata.outputName.empty()
                    ? output.primary
                    : output.name == m_metadata.outputName;

            if (!selected)
                continue;

            const int width = std::clamp(
                m_reservedWidth > 0
                    ? m_reservedWidth
                    : m_window->bounds().width(),
                0,
                std::max(0, output.bounds.width() - 1));

            m_manager->setExclusiveZone(
                this,
                wm::ScreenEdge::Left,
                width,
                output.name,
                false);

            return;
        }

        m_manager->clearExclusiveZone(this);
    }

    void apply()
    {
        if (m_surface)
            m_manager->setShellMetadata(m_surface, m_metadata);

        updateDockReservation();
    }

    // The bounds of the desktop's output: the one named, else the primary.
    base::Rect outputBounds() const
    {
        base::Rect output;
        const auto* displays = m_manager->displayManager();
        if (displays && displays->applied()) {
            for (const auto& logical : displays->applied()->logicalDisplays) {
                if (m_metadata.outputName.empty() ? logical.primary
                                                  : logical.waylandName == m_metadata.outputName)
                    output = logical.bounds;
            }
        } else if (const auto areas = m_manager->outputAreas(); !areas.empty()) {
            output = areas.front().bounds;
        }
        return output;
    }

    void placeOnOutput()
    {
        if (m_metadata.role != WindowRole::Desktop
            && m_metadata.role != WindowRole::Dock)
            return;
        const base::Rect output = outputBounds();
        if (output.isEmpty() || (m_metadata.hasPosition && m_metadata.position == output.topLeft()))
            return;
        const bool placed = m_metadata.hasPosition;
        m_metadata.position = output.topLeft();
        m_metadata.hasPosition = true;
        if (placed)
            apply();
    }

    // Relative to the output's origin, where the desktop is placed.
    void sendWorkArea()
    {
        if (!m_resource || m_metadata.role != WindowRole::Desktop)
            return;
        const base::Rect output = outputBounds();
        base::Rect area = output.isEmpty() ? base::Rect() : m_manager->restingWorkAreaForOutput(output);
        if (area.isEmpty())
            return;
        area.translate(-output.x(), -output.y());
        if (m_sentWorkArea && *m_sentWorkArea == area)
            return;
        m_sentWorkArea = area;
        cutefish_shell_surface_v1_send_work_area(m_resource, area.x(), area.y(), area.width(),
                                                 area.height());
    }

    wm::WindowManager* m_manager = nullptr;
    compositor::Surface* m_surface = nullptr;
    wl_resource* m_resource = nullptr;
    ShellWindowMetadata m_metadata;
    std::optional<base::Rect> m_sentWorkArea;
    int m_reservedWidth = 0;
    bool m_dockExpanded = false;
    uint64_t m_previousActiveId = 0;

    wm::Window* m_window = nullptr;
    base::Subscription m_windowAdded;
    base::Subscription m_windowRemoved;
    base::Subscription m_outputsChanged;
    base::Subscription m_zonesChanged;
};

void shellSurfaceDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void shellSurfaceSetRole(wl_client*, wl_resource* resource, uint32_t role)
{
    const std::optional<WindowRole> parsed = roleFromWayland(role);
    if (!parsed
        || (*parsed == WindowRole::Dock
            && wl_resource_get_version(resource) < 2)) {
        wl_resource_post_error(resource, CUTEFISH_SHELL_SURFACE_V1_ERROR_INVALID_ROLE,
                               "unknown role %u", role);
        return;
    }
    getUserDataAs<CutefishShellSurface>(resource)->setRole(*parsed);
}

void shellSurfaceSetFocusPolicy(wl_client*, wl_resource* resource, uint32_t policy)
{
    FocusPolicy parsed = FocusPolicy::Normal;
    switch (policy) {
    case CUTEFISH_SHELL_SURFACE_V1_FOCUS_POLICY_NORMAL:
        parsed = FocusPolicy::Normal;
        break;
    case CUTEFISH_SHELL_SURFACE_V1_FOCUS_POLICY_NO_FOCUS:
        parsed = FocusPolicy::NoFocus;
        break;
    default:
        wl_resource_post_error(resource, CUTEFISH_SHELL_SURFACE_V1_ERROR_INVALID_FOCUS_POLICY,
                               "unknown focus policy %u", policy);
        return;
    }
    getUserDataAs<CutefishShellSurface>(resource)->setFocusPolicy(parsed);
}

void shellSurfaceActivate(wl_client*, wl_resource* resource)
{
    getUserDataAs<CutefishShellSurface>(resource)->activate();
}

void shellSurfaceSetOutput(wl_client*, wl_resource* resource, const char* name)
{
    auto* surface = getUserDataAs<CutefishShellSurface>(resource);
    if (!surface->setOutput(base::strings::sanitizedUtf8(name))) {
        wl_resource_post_error(resource, CUTEFISH_SHELL_SURFACE_V1_ERROR_INVALID_OUTPUT,
                               "unknown logical output %s", name);
    }
}

void shellSurfaceSetDockLayout(
    wl_client*, wl_resource* resource,
    uint32_t reservedWidth, uint32_t surfaceWidth,
    uint32_t expanded)
{
    if (!getUserDataAs<CutefishShellSurface>(resource)
             ->setDockLayout(reservedWidth,
                             surfaceWidth,
                             expanded)) {
        wl_resource_post_error(
            resource,
            CUTEFISH_SHELL_SURFACE_V1_ERROR_INVALID_DOCK_LAYOUT,
            "Invalid trusted dock layout");
    }
}

const struct cutefish_shell_surface_v1_interface kShellSurfaceImplementation = {
    shellSurfaceDestroy,
    shellSurfaceSetRole,
    shellSurfaceSetFocusPolicy,
    shellSurfaceActivate,
    shellSurfaceSetOutput,
    shellSurfaceSetDockLayout,
};

void shellDestroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void shellGetShellSurface(wl_client* client, wl_resource* resource, uint32_t id,
                          wl_resource* surfaceResource)
{
    auto* shell = getUserDataAs<WaylandCutefishShell>(resource);
    compositor::Surface* surface = surfaceFromResource(surfaceResource);
    if (!surface) {
        wl_resource_post_error(resource, CUTEFISH_SHELL_V1_ERROR_ROLE,
                               "the surface is already gone");
        return;
    }
    if (shell->windowManager()->shellMetadata(surface)) {
        wl_resource_post_error(resource, CUTEFISH_SHELL_V1_ERROR_ROLE,
                               "the surface already has a cutefish_shell_surface_v1");
        return;
    }

    wl_resource* shellSurfaceResource =
        wl_resource_create(client, &cutefish_shell_surface_v1_interface,
                           wl_resource_get_version(resource), id);
    if (!shellSurfaceResource) {
        wl_client_post_no_memory(client);
        return;
    }

    auto shellSurface =
        std::make_unique<CutefishShellSurface>(shell->windowManager(), surface, shellSurfaceResource);
    // An unconfigured shell surface is already claimed, so a second
    // get_shell_surface on the same wl_surface is caught above.
    shell->windowManager()->setShellMetadata(surface, ShellWindowMetadata {});
    setImplementation(shellSurfaceResource, &kShellSurfaceImplementation, std::move(shellSurface));
}

// A pin follows the compositor's task list, including windows which predate
// the shell. Resolve actions again on the compositor thread so a stale click
// cannot affect a different application after a focus change.
class DockApplication final : public wm::WindowObserver
{
public:
    DockApplication(wm::WindowManager* manager, wl_resource* resource, std::string appId)
        : m_manager(manager), m_resource(resource), m_appId(std::move(appId))
    {
        for (auto* window : m_manager->windows())
            window->addObserver(this);
        m_added = m_manager->windowAdded.connect([this](wm::Window* window) {
            window->addObserver(this);
            update();
        });
        m_removed = m_manager->windowRemoved.connect([this](wm::Window* window) {
            window->removeObserver(this);
            update();
        });
        m_activated = m_manager->activeWindowChanged.connect([this](wm::Window*) { update(); });
        update();
    }

    ~DockApplication() override
    {
        for (auto* window : m_manager->windows())
            window->removeObserver(this);
    }

    void activate()
    {
        if (!m_manager->allowsActivation() || m_manager->keyboardGrab())
            return;
        for (auto* window : m_manager->mruWindowTracker()->buildMruWindowList()) {
            if (!matches(window))
                continue;
            if (window->isHidden())
                m_manager->unhideApplication(window);
            if (window->state()->isMinimized())
                window->restore();
            window->activate();
            return;
        }
    }

    void minimize()
    {
        if (!m_manager->allowsActivation() || m_manager->keyboardGrab())
            return;
        auto* active = activeTask();
        if (active && matches(active))
            active->minimize();
    }

    void onWindowApplicationIdChanged(wm::Window*) override { update(); }
    void onWindowStateTypeChanged(wm::Window*, wm::WindowStateType) override { update(); }
    void onWindowVisibilityChanged(wm::Window*, bool) override { update(); }
    void onWindowTransientParentChanged(wm::Window*, wm::Window*) override { update(); }
    void onWindowHiddenChanged(wm::Window*) override { update(); }

private:
    bool matches(const wm::Window* window) const
    {
        return !m_appId.empty() && window->applicationId() == m_appId
            && wm::canIncludeWindowInMruList(window);
    }

    wm::Window* activeTask() const
    {
        auto* active = m_manager->activation()->activeWindow();
        while (active && active->transientParent())
            active = active->transientParent();
        return active;
    }

    uint32_t state() const
    {
        const auto* active = activeTask();
        bool found = false;
        bool running = false;
        for (auto* window : m_manager->windows()) {
            if (!matches(window))
                continue;
            if (window == active)
                return CUTEFISH_DOCK_APPLICATION_V1_STATE_FOCUSED;
            found = true;
            if (!window->state()->isMinimized())
                running = true;
        }
        if (running)
            return CUTEFISH_DOCK_APPLICATION_V1_STATE_RUNNING;
        return found ? CUTEFISH_DOCK_APPLICATION_V1_STATE_MINIMIZED
                     : CUTEFISH_DOCK_APPLICATION_V1_STATE_CLOSED;
    }

    void update()
    {
        const auto current = state();
        if (m_sent == current)
            return;
        m_sent = current;
        cutefish_dock_application_v1_send_changed(m_resource, current);
    }

    wm::WindowManager* m_manager;
    wl_resource* m_resource;
    const std::string m_appId;
    std::optional<uint32_t> m_sent;
    base::Subscription m_added;
    base::Subscription m_removed;
    base::Subscription m_activated;
};

const struct cutefish_dock_application_v1_interface kDockApplicationImplementation = {
    [](wl_client*, wl_resource* resource) { wl_resource_destroy(resource); },
    [](wl_client*, wl_resource* resource) { getUserDataAs<DockApplication>(resource)->activate(); },
    [](wl_client*, wl_resource* resource) { getUserDataAs<DockApplication>(resource)->minimize(); },
};

void shellGetDockApplication(wl_client* client, wl_resource* resource, uint32_t id, const char* appId)
{
    auto* shell = getUserDataAs<WaylandCutefishShell>(resource);
    auto* pin = wl_resource_create(client, &cutefish_dock_application_v1_interface, 1, id);
    if (!pin) {
        wl_client_post_no_memory(client);
        return;
    }
    setImplementation(pin, &kDockApplicationImplementation,
                      std::make_unique<DockApplication>(shell->windowManager(), pin,
                                                        base::strings::sanitizedUtf8(appId)));
}

const struct cutefish_shell_v1_interface kShellImplementation = {
    shellDestroy,
    shellGetShellSurface,
    shellGetDockApplication,
};

void bindShell(wl_client* client, void* data, uint32_t version, uint32_t id)
{
    auto* shell = static_cast<WaylandCutefishShell*>(data);

    // The global filter already hides this interface; a bind must still be refused to anything but the trusted shell.
    if (!shell->privileged()->isTrusted(client)) {
        wl_client_post_implementation_error(client, "cutefish_shell_v1 is not available");
        return;
    }

    wl_resource* resource =
        wl_resource_create(client, &cutefish_shell_v1_interface,
                           std::min(version, kCutefishShellVersion), id);
    if (!resource) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(resource, &kShellImplementation, shell, nullptr);
}

} // namespace

WaylandCutefishShell::WaylandCutefishShell(wm::WindowManager* windowManager,
                                           PrivilegedClients* privileged)
    : m_windowManager(windowManager)
    , m_privileged(privileged)
{
}

wl_global* createCutefishShellGlobal(wl_display* display, WaylandCutefishShell* shell)
{
    wl_global* global = wl_global_create(display, &cutefish_shell_v1_interface,
                                         kCutefishShellVersion, shell, bindShell);
    if (!global)
        return nullptr;
    shell->privileged()->addPrivateGlobal(global);
    return global;
}

} // namespace cutefish::wayland

// Copyright 2026 Reion Wong <reionwong@gmail.com>
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "wayland/protocols/cutefish_shell.h"

#include <cutefish-shell-v1-server-protocol.h>

#include <algorithm>
#include <limits>
#include <map>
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

// Both v4 pins and v5 task streams include windows which predate the shell.
class DockObserver : public wm::WindowObserver
{
protected:
    explicit DockObserver(wm::WindowManager* manager) : m_manager(manager)
    {
        for (auto* window : m_manager->windows())
            window->addObserver(this);
        m_added = m_manager->windowAdded.connect([this](wm::Window* window) {
            window->addObserver(this);
            update();
        });
        m_removed = m_manager->windowRemoved.connect([this](wm::Window* window) {
            window->removeObserver(this);
            removed(window);
            update();
        });
        m_activated = m_manager->activeWindowChanged.connect([this](wm::Window*) { update(); });
    }

    ~DockObserver() override
    {
        for (auto* window : m_manager->windows())
            window->removeObserver(this);
    }

    wm::Window* activeTask() const
    {
        auto* active = m_manager->activation()->activeWindow();
        while (active && active->transientParent())
            active = active->transientParent();
        return active;
    }

    bool canControl() const
    {
        return m_manager->allowsActivation() && !m_manager->keyboardGrab();
    }

    void activateTask(wm::Window* window)
    {
        if (window->isHidden())
            m_manager->unhideApplication(window);
        if (window->state()->isMinimized())
            window->restore();
        window->activate();
    }

    wm::WindowManager* const m_manager;

private:
    virtual void update() = 0;
    virtual void removed(wm::Window*) { }

    void onWindowApplicationIdChanged(wm::Window*) override { update(); }
    void onWindowStateTypeChanged(wm::Window*, wm::WindowStateType) override { update(); }
    void onWindowVisibilityChanged(wm::Window*, bool) override { update(); }
    void onWindowTransientParentChanged(wm::Window*, wm::Window*) override { update(); }
    void onWindowHiddenChanged(wm::Window*) override { update(); }

    base::Subscription m_added;
    base::Subscription m_removed;
    base::Subscription m_activated;
};

class DockApplication final : public DockObserver
{
public:
    DockApplication(wm::WindowManager* manager, wl_resource* resource, std::string appId)
        : DockObserver(manager), m_resource(resource), m_appId(std::move(appId))
    {
        update();
    }

    void activate()
    {
        if (!canControl())
            return;
        for (auto* window : m_manager->mruWindowTracker()->buildMruWindowList()) {
            if (!matches(window))
                continue;
            activateTask(window);
            return;
        }
    }

    void minimize()
    {
        if (!canControl())
            return;
        auto* active = activeTask();
        if (active && matches(active))
            active->minimize();
    }

private:
    bool matches(const wm::Window* window) const
    {
        return !m_appId.empty() && window->applicationId() == m_appId
            && wm::canIncludeWindowInMruList(window);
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

    void update() override
    {
        const auto current = state();
        if (m_sent == current)
            return;
        m_sent = current;
        cutefish_dock_application_v1_send_changed(m_resource, current);
    }

    wl_resource* m_resource;
    const std::string m_appId;
    std::optional<uint32_t> m_sent;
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

// A token is only meaningful on its own trusted Dock resource. It never
// names a program, and is never reassigned after close or an app ID change.
class DockTasks final : public DockObserver, public compositor::SurfaceObserver
{
public:
    DockTasks(wm::WindowManager* manager, wl_resource* resource, compositor::Surface* dock)
        : DockObserver(manager), m_resource(resource), m_dock(dock)
    {
        m_dock->addSurfaceObserver(this);
        update();
    }

    ~DockTasks() override
    {
        if (m_dock)
            m_dock->removeSurfaceObserver(this);
        for (auto& [window, task] : m_tasks)
            if (task.target)
                window->setMinimizedGeometry({});
    }

    void onSurfaceDestroying(compositor::Surface*) override
    {
        m_dock = nullptr;
        update();
    }

    void activate(uint32_t token)
    {
        if (auto* window = resolve(token); window && canControl())
            activateTask(window);
    }

    void minimize(uint32_t token)
    {
        if (auto* window = resolve(token); window && canControl() && activeTask() == window)
            window->minimize();
    }

    void setTarget(uint32_t token, int x, int y, int width, int height)
    {
        auto* window = resolve(token);
        if (!window || x < 0 || y < 0 || width <= 0 || height <= 0
            || x > 32768 - width || y > 32768 - height)
            return;
        auto& task = m_tasks.at(window);
        task.target = base::Rect(x, y, width, height);
        place(window, task);
    }

private:
    struct Task {
        uint32_t token;
        std::string appId;
        uint32_t state;
        std::optional<base::Rect> target;
        uint64_t panelId = 0;
    };

    bool validDock() const
    {
        const auto* role = m_dock ? m_manager->shellMetadata(m_dock) : nullptr;
        return role && role->role == WindowRole::Dock;
    }

    wm::Window* resolve(uint32_t token) const
    {
        if (validDock()) {
            for (const auto& [window, task] : m_tasks) {
                if (task.token == token && task.appId == window->applicationId()
                    && wm::canIncludeWindowInMruList(window))
                    return window;
            }
        }
        return nullptr;
    }

    // The initial inventory and target requests can precede the first map.
    void place(wm::Window* window, Task& task)
    {
        auto* panel = m_manager->windowForSurface(m_dock);
        if (panel && panel->role() == WindowRole::Dock && panel->rootSurface() == m_dock) {
            task.panelId = panel->id();
            window->setMinimizedGeometry(panel, *task.target);
        }
    }

    void removed(wm::Window* window) override
    {
        auto it = m_tasks.find(window);
        if (it == m_tasks.end())
            return;
        const auto& task = it->second;
        cutefish_dock_tasks_v1_send_changed(m_resource, task.token, task.appId.c_str(),
                                            CUTEFISH_DOCK_APPLICATION_V1_STATE_CLOSED);
        if (task.target)
            window->setMinimizedGeometry({});
        m_tasks.erase(it);
    }

    void update() override
    {
        const bool enabled = validDock();
        const auto* active = activeTask();
        for (auto* window : m_manager->windows()) {
            if (!enabled || !wm::canIncludeWindowInMruList(window)) {
                removed(window);
                continue;
            }
            const auto& id = window->applicationId();
            auto it = m_tasks.find(window);
            if (it != m_tasks.end() && it->second.appId != id) {
                removed(window);
                it = m_tasks.end();
            }
            if (it == m_tasks.end()) {
                if (!m_nextToken)
                    continue;
                it = m_tasks.emplace(window, Task{m_nextToken++, id,
                    CUTEFISH_DOCK_APPLICATION_V1_STATE_CLOSED, std::nullopt}).first;
            }
            auto& task = it->second;
            if (task.target && !task.panelId)
                place(window, task);
            const uint32_t state = window == active ? CUTEFISH_DOCK_APPLICATION_V1_STATE_FOCUSED
                : window->state()->isMinimized() ? CUTEFISH_DOCK_APPLICATION_V1_STATE_MINIMIZED
                                                 : CUTEFISH_DOCK_APPLICATION_V1_STATE_RUNNING;
            if (state != task.state) {
                task.state = state;
                cutefish_dock_tasks_v1_send_changed(m_resource, task.token, id.c_str(), state);
            }
        }
    }

    wl_resource* const m_resource;
    compositor::Surface* m_dock;
    std::map<wm::Window*, Task> m_tasks;
    uint32_t m_nextToken = 1;
};

const struct cutefish_dock_tasks_v1_interface kDockTasksImplementation = {
    [](wl_client*, wl_resource* resource) { wl_resource_destroy(resource); },
    [](wl_client*, wl_resource* resource, uint32_t token) {
        getUserDataAs<DockTasks>(resource)->activate(token);
    },
    [](wl_client*, wl_resource* resource, uint32_t token) {
        getUserDataAs<DockTasks>(resource)->minimize(token);
    },
    [](wl_client*, wl_resource* resource, uint32_t token, int32_t x, int32_t y, int32_t w, int32_t h) {
        getUserDataAs<DockTasks>(resource)->setTarget(token, x, y, w, h);
    },
};

void shellGetDockTasks(wl_client* client, wl_resource* resource, uint32_t id, wl_resource* dock)
{
    auto* manager = getUserDataAs<WaylandCutefishShell>(resource)->windowManager();
    auto* surface = surfaceFromResource(dock);
    auto* metadata = surface ? manager->shellMetadata(surface) : nullptr;
    if (!metadata || metadata->role != WindowRole::Dock) {
        wl_resource_post_error(resource, CUTEFISH_SHELL_V1_ERROR_ROLE, "expected a trusted Dock");
        return;
    }
    auto* tasks = wl_resource_create(client, &cutefish_dock_tasks_v1_interface, 1, id);
    if (!tasks) {
        wl_client_post_no_memory(client);
        return;
    }
    setImplementation(tasks, &kDockTasksImplementation,
                      std::make_unique<DockTasks>(manager, tasks, surface));
}

const struct cutefish_shell_v1_interface kShellImplementation = {
    shellDestroy,
    shellGetShellSurface,
    shellGetDockApplication,
    shellGetDockTasks,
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

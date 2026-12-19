# Nord Compositor

**Window management, graphical composition and desktop infrastructure for NordOS.**

Nord Compositor is the Wayland-based graphical environment
being developed for Nord Software operating systems.

It provides the foundation for the NordOS desktop and the
dedicated writing environment of TypewriterOS.

## Where to develop

The active NordOS desktop compositor lives in
[`NordOS/desktop/NordCompositor`](https://github.com/serjykalstryke/NordOS/tree/main/desktop/NordCompositor).
For NordOS changes, use the [Forge development guide](https://github.com/serjykalstryke/NordOS/blob/main/docs/DEVELOPMENT.md) and work
in that checkout. This standalone repository also provides the release
history used by TypewriterOS.

## Responsibilities

- Graphical surface composition.
- Window management.
- Display and input integration.
- Desktop shell infrastructure.
- Session locking.
- Xwayland integration.
- Application-specific appliance modes.
- Execution-aware graphical resource mediation.

The current implementation combines window management,
desktop shell, lock screen and compositor responsibilities.

Its Wayland server and window-management architecture
originated in Cutefish Compositor.

## NordOS integration

Nord Compositor participates in NordOS's separation of
user content, application execution and kernel-facing
resources.

Recent development includes registration of isolated
application executions and mediation of file drops through
the Nord User API.

The compositor defers authorized file transfers until the
appropriate application-resource approval is obtained.

It is one participant in NordOS's resource mediation
architecture, not a replacement for all operating-system
security boundaries.

### Protected installation prompts

The isolated NordOS launcher can pass a private, root-created socket
to the compositor with `--protected-authorization-fd`. The compositor
owns the dialog and accepts input only after every active output
presents the protected scene. A session lock supersedes the dialog.

Each request carries the account, action, application, publisher,
version, nonce and transaction digest. The compositor returns a
transaction-bound submission or cancellation. A separate one-use
stream carries the password to the PAM helper. Thor decides whether
the action is authorized.

The development preview uses `--authorization-preview` with
`--authorization-broker-fd`. It accepts dummy digits and uses a
separate protocol. Preview messages cannot authorize an installation.

## TypewriterOS integration

Nord Compositor supports a single-application appliance mode.

TypewriterOS uses this infrastructure to provide a dedicated
Nord Write environment rather than a conventional desktop.

TypewriterOS pins a standalone compositor release in its
[release inputs](https://github.com/serjykalstryke/TypewriterOS/blob/main/distribution/release-inputs.tsv).
That release and the active NordOS desktop checkout are separate inputs.

## Desktop design direction

The target NordOS desktop follows the Nord SoftGlass design
language and Human Interface Guidelines.

Planned desktop experiences include:

- A full-height left-side dock.
- Nord Grid.
- Nord Launcher.
- Nord HUD.
- Task-oriented Nord Spaces.
- A floating System Status Pill.
- Integrated screensavers and session transitions.
- Consistent window management and tiling controls.

These describe the intended desktop architecture.
The complete NordOS shell migration remains under development.

## Development status

Nord-specific development includes:

- Single-application appliance mode.
- Versioned compositor packaging.
- Execution-aware Wayland resource mediation.
- Integration with NordOS and TypewriterOS.

The documented December 2026 native system upgrade recorded
six passing compositor tests.

The compositor has migrated to native Nord Toolkit and
Nord Framework dependencies.

The native migration passed all 163 registered CTest entries
in the development environment. Staged runtime validation
confirmed native Framework library resolution without the
legacy Cutefish toolkit.

Some optional external application compatibility tests
were skipped because their test applications were unavailable.

Inherited protocol identifiers and executable names remain
for compatibility during the wider NordOS migration.

## Building the standalone source

For the integrated desktop build, use Forge in NordOS. The following
instructions apply to this standalone tree.

The current implementation requires C++20, CMake 3.22
or newer, the compatible toolkit and framework dependencies,
Wayland 1.23 or newer, and wayland-protocols 1.39 or newer.

Additional dependencies include libseat, DRM, GBM, EGL,
GLES, libinput, libudev, xkbcommon and text-rendering libraries.

The inherited runtime uses Xwayland and adwaita-icon-theme.

Build against the matching development environment:

    cmake -S . -B build
    cmake --build build

Enable and run tests:

    cmake -S . -B build -DBUILD_TESTING=ON
    cmake --build build
    ctest --test-dir build --output-on-failure

Use staged installations or the appropriate NordOS packaging
workflow. Avoid replacing the compositor of an active session
with an unvalidated development build.

## Related projects

- [NordOS](https://github.com/serjykalstryke/NordOS)
- [Nord Toolkit](https://github.com/serjykalstryke/NordToolkit)
- [Nord Framework](https://github.com/serjykalstryke/NordFramework)
- [TypewriterOS](https://github.com/serjykalstryke/TypewriterOS)

## History and attribution

Nord Compositor originated from
[Cutefish Compositor](https://github.com/cutefishos/cutefish-compositor).

Its Wayland server and window-management design draw from
Chromium's Exo and Ash.

The pointer acceleration implementation in
src/input/pointer_acceleration.cpp uses parametric acceleration
curves reimplemented from Apple's IOHIDFamily. Its curve table
is derived from the IOHIDFamily generic HID pointer table,
converted from 16.16 fixed point.

## License

BSD-3-Clause. See [LICENSE](LICENSE).

Additional applicable notices:

- [Chromium license](LICENSE.chromium)
- [Sommelier license](LICENSE.sommelier)
- [Apple Public Source License 2.0](LICENSE.apsl)

The pointer acceleration implementation is subject to APSL 2.0.

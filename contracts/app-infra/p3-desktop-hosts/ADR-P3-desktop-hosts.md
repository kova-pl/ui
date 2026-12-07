# ADR-P3: implement Windows and Linux SDL plus native host SurfaceSlot embedding (KOV-949)

## Context & Scope
Support HWND/DirectComposition and Wayland/X11/GTK4 SurfaceSlot ownership, multi-monitor DPI, and shared-texture compositing with explicit restricted-mode capability declarations.

### Implementation Scope
- Support Win32 HWND/DirectComposition and Linux Wayland/X11/GTK4 SurfaceSlot
- Document z-order, clip, and overlay capability differences across three desktops

## Acceptance Gates & Verification
- Three-desktop embedding, move, resize, and teardown validated
- Restricted child-window mode explicitly declared via capabilities

## Affected APIs & Regression Boundaries
- `x.infra.platform.DesktopEmbedMode`
- `x.infra.platform.DesktopHostSlot`
- `x.infra.platform.verify_desktop_slot`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

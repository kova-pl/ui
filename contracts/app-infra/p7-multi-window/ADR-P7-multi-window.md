# ADR-P7: complete multi-window lifecycle, external host embedding, and pluggable platform trait (KOV-981)

## Context & Scope
Unify multi-window/surface/component lifecycles, cross-window drag/focus, monitor scale changes, and pluggable non-SDL backend evaluation without duplicating UI logic.

### Implementation Scope
- Coordinate multi-window focus, cross-window drag, monitor scale changes, and external host embedding
- Support pluggable platform backends without duplicating UI semantics

## Acceptance Gates & Verification
- Multi-window and multi-GPU-surface tests pass with zero event or resource leaks
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.platform.PlatformPluginKind`
- `x.infra.platform.MultiWindowCoordinator`
- `x.infra.platform.verify_no_cross_window_leak`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

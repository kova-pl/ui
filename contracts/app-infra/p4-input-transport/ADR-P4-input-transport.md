# ADR-P4: unify IME preedit, focus traversal, pointer capture, and clipboard transport (KOV-957)

## Context & Scope
Wire x.ui KeyEvent/PointerEvent/WheelEvent, TextInputClient, and DualFocusChannel for IME preedit/commit, pointer capture/cancel, wheel fallback, clipboard, and DPI without double dispatch.

### Implementation Scope
- Map IME preedit/commit, pointer capture/cancel, wheel fallback, and clipboard onto x.ui events
- Protect IME focus from Agent hijacking and ensure out-of-bounds drag release

## Acceptance Gates & Verification
- Native <-> self-drawn Tab traversal and scroll bubbling verified
- Zero double-dispatch across IME and pointer capture lifecycles

## Affected APIs & Regression Boundaries
- `x.infra.platform.InputTransportState`
- `x.infra.platform.ImeFocusChannel`
- `x.infra.platform.verify_no_double_dispatch`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

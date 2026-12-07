# ADR-U2: implement component-level hybrid vertical slice: native Input + GPU Chart + native siblings (KOV-945)

## Context & Scope
Embed a self-drawn GPU Chart UiNode alongside native Input and Text siblings in an existing macOS native host with reactive props, pointer/wheel/tab focus routing, and CDP node visibility.

### Implementation Scope
- Single @view tree composes Row/Column/Text/Input/GpuChart without rewriting full window
- Parent layout assigns bounds, clip, and scroll; reactive props update chart cleanly
- Keyboard Tab cycles NativeInput -> GpuChart -> NativeSibling and CDP exposes node identity

## Acceptance Gates & Verification
- Click/drag/wheel events route to real UI handlers on both native and GPU chart nodes
- Tab traversal moves seamlessly across native Input and self-drawn GPU Chart

## Affected APIs & Regression Boundaries
- `x.infra.ui_drawn.HybridSliceState`
- `x.infra.ui_drawn.next_tab_target`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-U5: support bidirectional native-to-drawn and drawn-to-native composable subtrees (KOV-969)

## Context & Scope
Allow ordinary @view trees to embed View/Text/Input/Overlay inside self-drawn boundaries and embed native control islands inside GPU hosts with zero SDL/GPU handles exposed to business code.

### Implementation Scope
- Validate both native->drawn->nested UI and drawn->native input embedding directions
- Publish real z-order constraints and keep Web/TUI semantic fallbacks intact

## Acceptance Gates & Verification
- Both embedding directions verified with typed props, events, intrinsic measure, and virtual a11y
- Zero SDL/GPU handles exposed to application @view code

## Affected APIs & Regression Boundaries
- `x.infra.ui_drawn.NestingDirection`
- `x.infra.ui_drawn.ComposableSubtreeSpec`
- `x.infra.ui_drawn.verify_no_handle_leak_to_ui`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

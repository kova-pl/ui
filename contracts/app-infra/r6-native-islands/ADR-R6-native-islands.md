# ADR-R6: implement nested self-drawn subtrees and native control island compositing (KOV-975)

## Context & Scope
Support multi-level self-drawn boundaries, multiple component surfaces, and native control islands with explicit surface-stacking capability checks and honest native child-view limitations.

### Implementation Scope
- Compose multi-level drawn subtrees with embedded native control islands via shared compositor
- Diagnose unsupported arbitrary z-order stacking over real native child views

## Acceptance Gates & Verification
- Complex editor scene (chart + native Input + popup + scroll) matches platform matrix
- Unsupported native stacking returns structured diagnostic

## Affected APIs & Regression Boundaries
- `x.infra.render.IslandStackingPolicy`
- `x.infra.render.NativeIslandSurface`
- `x.infra.render.verify_island_stacking`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-R3: implement incremental DisplayList, dirty reasons, and persistent offscreen layers (KOV-951)

## Context & Scope
Connect ReactiveGraph/Store/Lens paint/layout/composite dirty flags with stable node keys, cache generations, damage propagation, scroll transforms, and persistent offscreen layers without assuming swapchain preservation.

### Implementation Scope
- Propagate paint/layout/composite dirty reasons via stable node keys and cache generations
- Reuse offscreen layers across scroll transforms with zero idle GPU submissions

## Acceptance Gates & Verification
- Leaf mutations avoid rebuilding sibling DisplayLists
- Partial redraw pixels match full redraw pixels with 0 idle submits

## Affected APIs & Regression Boundaries
- `x.infra.render.DirtyReason`
- `x.infra.render.IncrementalLayerCache`
- `x.infra.render.verify_incremental_parity`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-U3: unify self-drawn component props, keyed lifecycle, and reactive dirty snapshots (KOV-953)

## Context & Scope
Integrate self-drawn components with @view/UiNode, Rx/ReactiveGraph, and UiKey/OwnerHandle for mount/update/measure/paint/dispose, read-only paint snapshots, and deferred GPU cleanup on unmount.

### Implementation Scope
- Bind UiKey/OwnerHandle to mount/update/measure/paint/dispose with read-only paint snapshots
- Cancel tasks and defer GPU resource reclamation safely on unmount

## Acceptance Gates & Verification
- Sibling state edits do not repaint unrelated drawn components
- Keyed reorder preserves component state and unmount cancels pending work

## Affected APIs & Regression Boundaries
- `x.infra.ui_drawn.DrawnLifecyclePhase`
- `x.infra.ui_drawn.KeyedDrawnOwner`
- `x.infra.ui_drawn.verify_keyed_lifecycle`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

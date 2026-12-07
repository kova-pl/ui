# ADR-R4: implement shared compositor layering, rounded clip, and overlay hit-test contract (KOV-959)

## Context & Scope
Handle z-order, premultiplied alpha, rounded clips, scroll, and popups in a shared compositor while distinguishing texture-composited layers from restricted native child windows.

### Implementation Scope
- Shared compositor handles z-order, rounded clip, scroll, popups, and transparent hit pass-through
- Explicitly diagnose restricted native child-window stacking limits

## Acceptance Gates & Verification
- Hit regions match rendered geometry across nested scroll/clip/overlay
- Restricted native child layers emit structured capability diagnostics

## Affected APIs & Regression Boundaries
- `x.infra.render.LayerCompositeKind`
- `x.infra.render.OverlayClipNode`
- `x.infra.render.verify_hit_draw_parity`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

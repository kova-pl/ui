# ADR-R2: implement Kova basic 2D GPU renderer, embedded texture compositing, and software reference (KOV-943)

## Context & Scope
Implement instanced rect/rounded/border/image/glyph atlas rendering with scissor clipping, shared texture compositing for embedded components, and a minimal software reference path without requiring Vello.

### Implementation Scope
- GPU instancing/SDF for rectangles, rounded borders, images, and glyph atlas with scissor clipping
- Shared texture compositing for multiple embedded components with independent clips, opacity, and bounds
- Minimal deterministic software reference rasterizer with zero Vello dependency

## Acceptance Gates & Verification
- Golden verification for rect/border/rounded/image/glyph primitives
- Two embedded components compose independently with distinct clip, alpha, and size without Vello

## Affected APIs & Regression Boundaries
- `x.infra.render.BatchDrawStats`
- `x.infra.render.EmbeddedSurfaceSlotCompose`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

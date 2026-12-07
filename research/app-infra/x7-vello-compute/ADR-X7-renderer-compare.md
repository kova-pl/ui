# ADR-X7: compare Kova renderer, Vello, GPU compute batching, and WGSL codegen on shared scenes (KOV-987)

## Context & Scope
Evaluate Kova renderer, optional precompiled Vello, and GPUI-style compute batching on identical DisplayList/chart/terminal/path scenes with objective rejection of underperforming options.

### Implementation Scope
- Compare Kova, Vello, and compute-batching across perf, quality, VRAM, bundle size, and FFI risk
- Explicitly reject options failing complexity or shared-device safety thresholds

## Acceptance Gates & Verification
- Shared-scene comparison data and adoption/rejection ADR published reproducibly
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.research.RendererDecision`
- `x.infra.research.RendererComparisonSuite`
- `x.infra.research.verify_objective_rejection`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

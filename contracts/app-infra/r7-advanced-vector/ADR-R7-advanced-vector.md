# ADR-R7: implement advanced vector/GPU-driven batching and optional precompiled Vello comparison (KOV-983)

## Context & Scope
Explore complex paths, masks/filters, tile/compute batching, and optional precompiled Vello bridge using isolated contexts without raw Rust/C handle swapping.

### Implementation Scope
- Benchmark tile/compute batching and optional precompiled Vello against default Kova 2D renderer
- Forbid raw Rust/C GPU handle aliasing and define explicit adoption thresholds and fallback

## Acceptance Gates & Verification
- Quality, throughput, bundle size, and FFI cost compared with explicit fallback to Kova renderer
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.render.VectorBackendMode`
- `x.infra.render.VelloOptionalBridge`
- `x.infra.render.verify_vello_strictly_optional`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

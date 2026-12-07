# ADR-G8: research restricted Kova-to-WGSL shader subset and compute/indirect GPU capabilities (KOV-990)

## Context & Scope
Evaluate restricted Kova->WGSL lowering, compute/indirect draw, and WebGPU portability against hand-written WGSL with explicit adoption thresholds and zero mandatory dependency.

### Implementation Scope
- Compare restricted Kova->WGSL subset and compute/indirect draws against manual WGSL
- Document counterexamples, benchmarks, and ADR keeping the feature strictly optional

## Acceptance Gates & Verification
- Benchmarks, counterexamples, and ADR recorded without making Kova->WGSL a mandatory dependency
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.graphics.ShaderAdoptionVerdict`
- `x.infra.graphics.KovaWgslExperiment`
- `x.infra.graphics.verify_optional_shader_study`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

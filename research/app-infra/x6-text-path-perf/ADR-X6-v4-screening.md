# ADR-X6: benchmark complex text, vector paths, and color performance for V4 screening (KOV-979)

## Context & Scope
Compare Kova primitive renderer + HarfBuzz/FreeType against Vello and mature text pipelines across mixed scripts, paths, layers, and low-end devices without premature dependency replacement.

### Implementation Scope
- Record correctness goldens, bundle size, and runtime/build costs for Kova vs Vello candidates
- Capture failure cases and screen V4 candidates without committing premature rewrites

## Acceptance Gates & Verification
- Goldens, failure cases, and objective V4 screening criteria persisted reproducibly
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.research.V4CandidateVerdict`
- `x.infra.research.ComplexRenderScreening`
- `x.infra.research.verify_no_premature_replace`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

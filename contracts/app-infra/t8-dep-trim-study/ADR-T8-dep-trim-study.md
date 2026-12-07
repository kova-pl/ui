# ADR-T8: study HarfBuzz/FreeType feature trimming and pure-Kova text replacement boundaries (KOV-992)

## Context & Scope
Evaluate HarfBuzz/FreeType feature trimming, OS font APIs, and pure-Kova boundaries using official Unicode conformance suites and license audits, retaining mature libraries by default.

### Implementation Scope
- Evaluate HB/FT feature trimming vs system APIs vs pure-Kova algorithms on official Unicode suites
- Retain HarfBuzz/FreeType for complex shaping unless quality/perf/maintenance thresholds are met

## Acceptance Gates & Verification
- Unicode conformance data, license report, and data-driven ADR delivered
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.text.ReplacementDecision`
- `x.infra.text.FontDependencyStudy`
- `x.infra.text.verify_data_driven_text_adr`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

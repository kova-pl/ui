# ADR-N8: implement native dependency slimming, feature-gated optional packages, and SBOM budget (KOV-988)

## Context & Scope
Measure package size and link/load latency for dynamic vs static builds, isolate optional Vello/libghostty-vt packages behind features, and emit SBOM and size-budget reports.

### Implementation Scope
- Gate optional Vello and libghostty-vt packages behind explicit features
- Emit data-driven SBOM and binary size/link-time budget reports

## Acceptance Gates & Verification
- All apps maintain 0 daily third-party source compilations with SBOM and budget gates
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.native.FeatureTrimMode`
- `x.infra.native.DepSizeBudgetReport`
- `x.infra.native.verify_optional_pkg_isolation`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

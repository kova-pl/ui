# ADR-N7: implement reproducible native artifact builds and cross-target ABI regression matrix (KOV-980)

## Context & Scope
Pin release-CI compiler/source/deps/flags/provenance with cross-target ABI/symbol/struct-layout regression gates, I-8 signing, rollback, and offline cache verification.

### Implementation Scope
- Pin release-CI inputs and validate identical digests or documented non-determinism sources
- Enforce cross-target ABI symbol/layout regression, rollback, and offline CI cache

## Acceptance Gates & Verification
- Identical inputs yield identical artifact digests or documented provenance diffs
- Rollback and offline cache verified with 0 implicit CI deps

## Affected APIs & Regression Boundaries
- `x.infra.native.ReproducibilityVerdict`
- `x.infra.native.AbiRegressionMatrix`
- `x.infra.native.verify_reproducible_digest`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

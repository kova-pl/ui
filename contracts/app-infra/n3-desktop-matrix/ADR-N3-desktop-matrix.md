# ADR-N3: publish Linux and Windows precompiled native binary matrix (KOV-948)

## Context & Scope
Establish x64/arm64 targets with MSVC/glibc baselines, system/import libs, C ABI header digests, and licenses across all three desktop platforms.

### Implementation Scope
- Define Linux x64/arm64 glibc and Windows x64 MSVC baselines
- Verify C ABI header digests, import libs, and SPDX licenses
- Reject wrong CRT, missing target, or symbol mismatch fail-closed

## Acceptance Gates & Verification
- Three-desktop clean build verified with precompiled artifacts only
- Wrong CRT and missing target negative cases fail closed

## Affected APIs & Regression Boundaries
- `x.infra.native.DesktopMatrixStatus`
- `x.infra.native.DesktopTargetMatrix`
- `x.infra.native.verify_desktop_matrix`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

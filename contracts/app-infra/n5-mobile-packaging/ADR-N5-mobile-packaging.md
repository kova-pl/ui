# ADR-N5: deliver iOS and Android precompiled native packages and SDK packaging contract (KOV-964)

## Context & Scope
Package signed XCFramework/static iOS device+simulator and Android ABI .so artifacts with min SDK, licenses, and release-CI-only mobile entry shims.

### Implementation Scope
- Package signed iOS XCFramework and Android ABI .so artifacts with min SDK and SPDX licenses
- Build required mobile entry shims strictly in release CI, never during app dev builds

## Acceptance Gates & Verification
- iOS and Android clean app packaging verified with 0 Cargo/CMake invocations
- Required platform SDK and signing limits explicitly documented

## Affected APIs & Regression Boundaries
- `x.infra.native.MobileArtifactKind`
- `x.infra.native.MobilePackageManifest`
- `x.infra.native.verify_mobile_packaging`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-N6: implement release linking policy, loader/rpath signing, and distribution audit (KOV-972)

## Context & Scope
Support static and controlled-dynamic release linking across Windows DLL, macOS rpath/sign/notarize, Linux loader, and mobile signing with traceable SBOM and lock upgrades.

### Implementation Scope
- Configure Windows DLL, macOS rpath/notarize, Linux loader, and mobile signing policies
- Enforce traceable SBOM, debug symbols, license audit, and backward-compatible lock upgrades

## Acceptance Gates & Verification
- Artifacts launch cleanly on fresh target machines
- ABI drift and missing dynamic dependencies fail closed

## Affected APIs & Regression Boundaries
- `x.infra.native.ReleaseLinkPolicy`
- `x.infra.native.DistributionAuditRecord`
- `x.infra.native.verify_release_audit`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

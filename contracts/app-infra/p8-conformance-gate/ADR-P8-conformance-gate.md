# ADR-P8: deliver platform conformance matrix, OS ABI maintenance gates, and shim-reduction study (KOV-989)

## Context & Scope
Publish desktop/mobile capability matrices, OS upgrade ABI checks, native-island z-order docs, fallback policies, and shim-minimization findings.

### Implementation Scope
- Verify three-desktop and mobile capability smoke gates with actionable failure diagnostics
- Preserve existing application code with zero breaking changes

## Acceptance Gates & Verification
- Supported desktop/mobile smoke gates pass with structured diagnostics and zero UI regressions
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.platform.ConformanceGateStatus`
- `x.infra.platform.PlatformMaintenanceGate`
- `x.infra.platform.verify_conformance_gate`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

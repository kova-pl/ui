# ADR-G3: deliver cross-desktop WebGPU adapter selection and unified device-loss recovery (KOV-950)

## Context & Scope
Unify Metal, DX12, and Vulkan capability negotiation, surface format selection, resize/suspend, shared multi-component device access, and deterministic device-loss recreation or fallback.

### Implementation Scope
- Negotiate Metal/DX12/Vulkan surface formats, present modes, and shared device resources
- Implement deterministic device-loss recreation or explicit degraded fallback

## Acceptance Gates & Verification
- Stale handles fail closed across all three desktop backends
- Device loss triggers clean resource rebuild or structured fallback

## Affected APIs & Regression Boundaries
- `x.infra.graphics.RecoveryOutcome`
- `x.infra.graphics.DesktopAdapterPolicy`
- `x.infra.graphics.verify_recovery_policy`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

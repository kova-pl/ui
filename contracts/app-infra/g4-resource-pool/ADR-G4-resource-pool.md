# ADR-G4: implement GPU staging ring, resource pools, deferred reclamation, and telemetry (KOV-958)

## Context & Scope
Add staging ring buffers, pipeline/texture pools, queue-completion deferred reclamation, component-dirty partial uploads, and batched FFI submission with zero busy polling.

### Implementation Scope
- Staging ring and deferred reclamation tied to queue completion
- Component-level dirty uploads and batched FFI submission with zero busy polling

## Acceptance Gates & Verification
- Continuous resize and dual-worktree runs exhibit zero VRAM leaks
- Draw/submit/CPU/GPU/VRAM telemetry collected without busy polling

## Affected APIs & Regression Boundaries
- `x.infra.graphics.PoolBudgetState`
- `x.infra.graphics.GpuResourcePoolSpec`
- `x.infra.graphics.verify_pool_budget`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

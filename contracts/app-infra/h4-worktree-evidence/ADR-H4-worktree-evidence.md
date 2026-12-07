# ADR-H4: connect multi-worktree UI evidence isolation and Agent interaction routing (KOV-962)

## Context & Scope
Reuse KOV-608/609/614/625/628 for isolated multi-worktree CDP endpoints, frame-epoch barriers, subtargets, backpressure, and targeted cleanup.

### Implementation Scope
- Isolate CDP endpoints, frame epochs, dirty reasons, and input routing across concurrent worktrees
- Enforce backpressure and clean teardown without cross-instance event leaks

## Acceptance Gates & Verification
- Dual parallel worktrees capture real screenshots and click chart/native inputs independently
- Zero cross-worktree event contamination

## Affected APIs & Regression Boundaries
- `x.infra.headless.WorktreeIsolationState`
- `x.infra.headless.WorktreeEvidenceSession`
- `x.infra.headless.verify_worktree_isolation`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

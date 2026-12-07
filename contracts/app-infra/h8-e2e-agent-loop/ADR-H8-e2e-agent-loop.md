# ADR-H8: verify end-to-end Agent edit-to-observe loop across hybrid UI, terminal, and dual worktrees (KOV-994)

## Context & Scope
Measure full edit->compile->load->layout->paint->capture->client p50/p95 with I-7/KOV-675 across hybrid UI, terminal, dual worktrees, and device loss without conflating 1ms compile with E2E latency.

### Implementation Scope
- Measure full 7-stage edit->compile->load->layout->paint->capture->client p50/p95
- Distinguish real native captures from offscreen/sim and verify dual-worktree & device-loss recovery

## Acceptance Gates & Verification
- Fixed workloads report full E2E p50/p95 separately from local compile time
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.headless.LoopCaptureProvenance`
- `x.infra.headless.E2eEditObserveMetrics`
- `x.infra.headless.verify_compile_not_conflated_with_e2e`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

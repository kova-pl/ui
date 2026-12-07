# ADR-B2: build four-stage terminal benchmark harness and end-to-end latency measurement (KOV-1003)

## Context & Scope
Separate parser-only, PTY-to-state, state-to-GPU, and input-to-present latency stages across idle, log flood, vim/htop, Unicode, 4K, and resize workloads with explicit unmeasured-target annotations.

### Implementation Scope
- Instrument four distinct latency stages: parser-only, PTY-to-state, state-to-GPU, input-to-present
- Define reproducible benchmark scripts for idle, cat/log flood, vim/htop, Unicode, 4K, and resize
- Explicitly label unmeasured external competitors to forbid inequivalent workload comparisons

## Acceptance Gates & Verification
- All four latency stages reported separately with CPU/GPU/RSS/alloc/dropped-frame counters
- Inequivalent workload comparisons and unmeasured claims are rejected by harness schema

## Affected APIs & Regression Boundaries
- `x.terminal.research.FourStageMetrics`
- `x.terminal.research.total_pipeline_us`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

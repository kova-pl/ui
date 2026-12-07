# ADR-B3: benchmark FFI batch sizes, dirty-row staging, and GPU row rendering bottlenecks (KOV-1007)

## Context & Scope
Measure 64KiB batch sizes, wake coalescing, per-cell getters vs row staging, atlas pressure, and lock p99 under 4K 60/120Hz log floods to establish data-driven batch/queue/frame budgets.

### Implementation Scope
- Compare 64KiB batching, wake coalescing, and row staging against per-cell C getters
- Record 4K 60/120Hz log-flood p95/p99, MB/s, alloc, RSS, and dirty-row ratio

## Acceptance Gates & Verification
- Data-driven batch, queue, and frame budgets established from reproducible measurements
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.research.BatchBudgetStatus`
- `x.terminal.research.FfiBatchExperiment`
- `x.terminal.research.verify_batch_budget`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

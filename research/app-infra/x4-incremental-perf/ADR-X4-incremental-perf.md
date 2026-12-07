# ADR-X4: benchmark incremental DisplayList, text caching, and headless performance budgets (KOV-963)

## Context & Scope
Measure full vs retained DisplayList, damage rects, HarfBuzz cache, and software vs offscreen GPU across idle, scroll, live chart, text edit, and dual-worktree workloads.

### Implementation Scope
- Record p50/p95 CPU/GPU time, VRAM, FFI call counts, and pixel error across 5 workloads
- Set data-driven budgets without fabricating unmeasured targets

## Acceptance Gates & Verification
- All 5 workloads (idle, scroll, chart, text, 2-worktree) include reproducible p50/p95 and FFI metrics
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.research.PerfBudgetVerdict`
- `x.infra.research.IncrementalPerfReport`
- `x.infra.research.verify_perf_report`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

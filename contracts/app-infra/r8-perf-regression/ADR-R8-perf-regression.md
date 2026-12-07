# ADR-R8: establish 60/120Hz render performance budgets and I-10 regression gates (KOV-991)

## Context & Scope
Integrate idle, scroll, live chart, terminal, and multi-window 60/120Hz render benchmarks with I-10 recording p95 CPU/GPU/damage/draw-calls/VRAM/allocs without pre-claiming targets.

### Implementation Scope
- Record reproducible p95 CPU/GPU/damage/draw-call/VRAM/alloc metrics across 60/120Hz workloads
- Separate target budgets from measured results in I-10 regression reports

## Acceptance Gates & Verification
- Fixed-environment reproducible benchmark and regression gate report delivered
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.render.RegressionGateStatus`
- `x.infra.render.RenderPerfBudgetGate`
- `x.infra.render.verify_targets_separated_from_actuals`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

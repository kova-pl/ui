# ADR-V7: optimize 120Hz GPU character grid, row reuse, and decoupled frame scheduling (KOV-1021)

## Context & Scope
Optimize row staging rings, glyph atlas, scroll-copy row reuse, local cursor refresh, decoupled output/UI scheduling targeting 8.33ms 120Hz/4K frames, and GPU-loss recovery.

### Implementation Scope
- Decouple high-frequency PTY output from UI frame scheduler with scroll-copy row reuse
- Target 8.33ms 120Hz/4K budget with zero idle polling, no stale frame overwrites, and GPU-loss recovery

## Acceptance Gates & Verification
- p50/p95/p99 frame metrics recorded; dirty-row frames match full repaint identically
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.view.FramePacingMode`
- `x.terminal.view.Grid120HzBudget`
- `x.terminal.view.verify_no_stale_frame_overwrite`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

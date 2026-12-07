# ADR-B5: benchmark 1/4/16/100 terminal sessions, scrollback compression, and incremental restore (KOV-1015)

## Context & Scope
Stress-test 1/4/16/100 sessions (headless exceeding visible panes), 4K streaming, 100MB-1GB logs, idle compression, remote RTT, and incremental vs full snapshot restore.

### Implementation Scope
- Measure p95/p99 latency, RSS, VRAM, CPU, throughput, and first-frame restore across 1..100 sessions
- Separate visible pane costs from headless session costs without borrowing Ghostty claims

## Acceptance Gates & Verification
- Reproducible multi-session budget report distinguishing visible vs headless workloads
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.research.ScaleTierKind`
- `x.terminal.research.MultiSessionBudgetReport`
- `x.terminal.research.verify_headless_vs_visible_split`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-B7: establish terminal performance regression gates and reproducible workload rankings (KOV-1023)

## Context & Scope
Integrate I-10 benchmarks comparing parser-only and full native terminal against Ghostty/Warp/Alacritty across ASCII/SGR/UTF8, 10MB-1GB, 4K 60/120Hz, vim, 16 panes, and RSS/VRAM with fixed hardware metadata.

### Implementation Scope
- Publish raw benchmark samples, fixed hardware/display/version metadata, and regression thresholds
- Mark any unmeasured target explicitly and keep target budgets separate from actual results

## Acceptance Gates & Verification
- Reproducible continuous benchmark and regression gate verified with zero fabricated samples
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.research.RankingSampleState`
- `x.terminal.research.TerminalRankingGate`
- `x.terminal.research.verify_raw_samples_and_separation`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

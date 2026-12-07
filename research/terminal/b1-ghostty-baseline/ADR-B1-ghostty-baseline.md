# ADR-B1: benchmark libghostty-vt C ABI compatibility, snapshot extraction, and PTY baseline (KOV-999)

## Context & Scope
Establish reproducible libghostty-vt C ABI corpus (ASCII, SGR, Unicode, scroll, random chunks) comparing per-cell C getters against batched row extraction, lock hold times, and allocation counts.

### Implementation Scope
- Build replayable ASCII/SGR/Unicode/scroll/random-chunk corpus for pinned libghostty-vt
- Compare per-cell C getters vs batched row extraction on lock hold p95 and heap allocations
- Record machine parameters, compiler flags, and RSS baseline without synthetic claims

## Acceptance Gates & Verification
- Fixed corpus replays identically across random chunk boundaries
- Batched snapshot extraction lowers lock hold time and eliminates per-cell allocations

## Affected APIs & Regression Boundaries
- `x.terminal.research.VtBaselineSample`
- `x.terminal.research.prefer_batched_extraction`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

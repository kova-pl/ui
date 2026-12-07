# ADR-B8: evaluate pure-Kova VT fast paths, minimal FFI, and V1-V4 long-term architecture verdict (KOV-1027)

## Context & Scope
Experiment with narrow pure-Kova SIMD/batched FFI parser/encoder/row-staging fast paths against pinned libghostty-vt differential corpus, retaining Ghostty by default unless data proves replacement worthwhile.

### Implementation Scope
- Differential-test narrow pure-Kova SIMD/row-staging fast paths against pinned libghostty-vt corpus
- Deliver V1-V4 terminal retrospective ADR retaining libghostty-vt default unless data justifies rewrite

## Acceptance Gates & Verification
- Reproducible differential fuzz/Unicode/TUI data and V1-V4 architecture verdict ADR delivered
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.research.LongTermVtVerdict`
- `x.terminal.research.VtArchitectureVerdict`
- `x.terminal.research.verify_no_ideological_rewrite`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

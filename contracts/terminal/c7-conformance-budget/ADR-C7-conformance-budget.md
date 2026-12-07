# ADR-C7: harden VT protocol conformance, segmented fast path, and per-session resource budgets (KOV-1020)

## Context & Scope
Cover DEC/ANSI/CSI/OSC/DCS/Kitty/Unicode/input encoders, libvt ABI upgrade corpus, PTY ring-buffer watermarks, multi-session fairness, and zero busy polling.

### Implementation Scope
- Verify DEC/ANSI/CSI/OSC/DCS/Kitty/Unicode corpus and libvt ABI upgrade matrix
- Enforce per-session ring watermarks, multi-session fairness, and zero busy polling

## Acceptance Gates & Verification
- Continuous random/real streams drop 0 bytes and never block UI; MB/s, RSS, and lock p99 recorded
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.core.FairnessState`
- `x.terminal.core.SessionResourceBudget`
- `x.terminal.core.verify_lossless_fair_sessions`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

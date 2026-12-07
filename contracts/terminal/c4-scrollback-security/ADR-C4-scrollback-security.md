# ADR-C4: implement bounded scrollback, reflow-safe selection/search, and secure OSC effects (KOV-1008)

## Context & Scope
Enforce dual byte/line scrollback budgets with idle compression, tracked-ref reflow selection, cancellable incremental search, and deny-by-default security policies for OSC 52/8/images.

### Implementation Scope
- Enforce byte and line scrollback limits with idle compression and reflow-safe selection
- Default-deny unauthorized OSC 52 clipboard writes, OSC 8 hyperlinks, and oversized images

## Acceptance Gates & Verification
- Cancellable incremental search and reflow-safe selection verified
- Malicious escape and overlong OSC fuzz cases fail closed within memory budget

## Affected APIs & Regression Boundaries
- `x.terminal.core.SecurityEffectDecision`
- `x.terminal.core.BoundedScrollbackSpec`
- `x.terminal.core.verify_scrollback_policy`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

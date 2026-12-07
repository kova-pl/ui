# ADR-W2: harden classic terminal shortcuts, focus routing, and safe raw fallback (KOV-1002)

## Context & Scope
Separate terminal-mode keys (Ctrl-C, Ctrl-D, bracketed paste, fullscreen TUI) from app shortcuts, enforce controlled clipboard/title effects, and guarantee safe classic fallback when shell integration is absent.

### Implementation Scope
- Route Ctrl-C/Ctrl-D/bracketed paste to PTY when terminal is focused without stealing TUI keys
- Maintain native Input <-> TerminalView Tab focus and safe close confirmation policy
- Reserve V2 block protocol hooks while defaulting cleanly to classic raw mode without shell integration

## Acceptance Gates & Verification
- Shell, vim, top, and less workflows receive uninterrupted terminal keys
- Absence of shell integration falls back seamlessly to classic raw terminal

## Affected APIs & Regression Boundaries
- `x.terminal.workbench.KeyDispatchTarget`
- `x.terminal.workbench.route_ctrl_c`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-V4: implement complete terminal mouse, selection, scrollback, IME, and virtual a11y (KOV-1009)

## Context & Scope
Compute cell/mouse coords from UiNode layout, distinguish host selection vs app mouse capture, support CJK IME preedit/commit, scrollback selection, URLs, and on-demand virtual a11y rows without leaking screen text to logs.

### Implementation Scope
- Separate host text selection from application mouse capture (vim/less)
- Provide on-demand virtual a11y rows and CJK IME preedit/commit without logging screen content

## Acceptance Gates & Verification
- Cross-component focus, scroll selection, nested clip/overlay, and CDP click/key parity pass
- Screen content never leaks into diagnostic logs

## Affected APIs & Regression Boundaries
- `x.terminal.view.MouseCaptureMode`
- `x.terminal.view.TerminalA11yPolicy`
- `x.terminal.view.verify_no_screen_log_leak`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

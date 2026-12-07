# ADR-W4: implement native command editor and virtualized block view with raw mode fallback (KOV-1010)

## Context & Scope
Enable native Kova UI command editor (multiline, history, IME) only when shell idle and integration are verified; switch to raw mode during execution/password/TUI and virtualize block views via VirtualList.

### Implementation Scope
- Activate native command editor strictly on verified shell-idle + shell-integration state
- Automatically drop to raw terminal on password prompts, running commands, or fullscreen TUI

## Acceptance Gates & Verification
- Ctrl-C, password prompts, interactive TUI, multiline paste, and block collapse/copy verified
- Editor disabled whenever shell state is indeterminate

## Affected APIs & Regression Boundaries
- `x.terminal.workbench.EditorActivationMode`
- `x.terminal.workbench.CommandEditorGuard`
- `x.terminal.workbench.verify_editor_activation`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

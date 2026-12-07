# ADR-W1: implement native classic terminal Workbench and reusable component SDK (KOV-998)

## Context & Scope
Build a native Kova UI classic terminal workbench using existing @view, Column/Row/Text/Input/Overlay/Scroll with TerminalView as a regular UiNode, supporting local shell tabs, themes, and Relay embedding without WebView/Electron.

### Implementation Scope
- Compose Workbench using existing Kova UI @view primitives with TerminalView as a normal UiNode
- Support local shell launch, minimal tab model, theme/font-size selection, and clean session close
- Verify both standalone native app and Relay embedded demo with zero WebView/Electron

## Acceptance Gates & Verification
- Native sibling controls remain clickable and focusable alongside TerminalView
- Zero WebView/Electron dependencies and no full-window self-draw requirement

## Affected APIs & Regression Boundaries
- `x.terminal.workbench.WorkbenchTab`
- `x.terminal.workbench.verify_native_no_webview`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

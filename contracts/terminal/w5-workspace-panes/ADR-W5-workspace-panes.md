# ADR-W5: build full terminal workbench with tabs, split panes, block history, and themes (KOV-1014)

## Context & Scope
Reuse existing splitter, focus, and VirtualList primitives for multi-pane workspaces (independent or explicit-owner mirror sessions), themes, font settings, CWD tracking, and local-only defaults.

### Implementation Scope
- Support 4+ concurrent split panes, tabs, themes, block history search, and workspace restore
- Keep single @view programming model and local-only default persistence

## Acceptance Gates & Verification
- 4-pane window handles concurrent interaction and tab switches with 0 dropped output
- Zero extra UI runtime introduced

## Affected APIs & Regression Boundaries
- `x.terminal.workbench.PaneOwnershipMode`
- `x.terminal.workbench.WorkspaceLayoutState`
- `x.terminal.workbench.verify_four_pane_workspace`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

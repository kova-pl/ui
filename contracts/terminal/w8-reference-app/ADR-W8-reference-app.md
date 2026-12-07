# ADR-W8: deliver reference native terminal application, Relay embed showcase, and SDK docs (KOV-1026)

## Context & Scope
Ship native terminal workbench (tabs/panes/editor/blocks/SSH/history/themes/opt-in recording/a11y) across standalone, Relay-embedded, and Headless modes with pinned native binary locks.

### Implementation Scope
- Validate standalone, Relay-embedded, and Headless modes with pinned native binary locks
- Publish desktop release smoke, support matrix, perf report, and honest mobile/Web capability docs

## Acceptance Gates & Verification
- Three-desktop release smoke and component SDK examples verified without overclaiming mobile/Web
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.workbench.AppDeployMode`
- `x.terminal.workbench.ReferenceTerminalSignoff`
- `x.terminal.workbench.verify_capability_honesty`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

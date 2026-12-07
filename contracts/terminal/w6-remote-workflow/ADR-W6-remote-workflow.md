# ADR-W6: add SSH profiles, remote block workflows, and opt-in recording management (KOV-1018)

## Context & Scope
Provide SSH profile management, explicit user-triggered block re-run/copy/export, default-off deletable session recordings, and reliable raw/TUI fallback over remote links.

### Implementation Scope
- Manage SSH profiles, reconnect state, block annotations/exports, and deletable opt-in recordings
- Require explicit user action for block re-run and keep raw VT consistent with block metadata

## Acceptance Gates & Verification
- SSH reconnect, long output, cancel, sensitive input redaction, and raw fallback verified
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.workbench.BlockRerunPolicy`
- `x.terminal.workbench.RemoteWorkbenchProfile`
- `x.terminal.workbench.verify_explicit_rerun_only`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-C8: stabilize TerminalSession SDK, UI-less CLI replay API, and optional engine boundary (KOV-1024)

## Context & Scope
Freeze transport/VT engine capability APIs, lifecycle, snapshot versioning, error semantics, and UI-less CLI replay testing while keeping any pure-Kova VT parser strictly experimental.

### Implementation Scope
- Freeze TerminalSession SDK, snapshot compatibility upgrades, and UI-less CLI replay harness
- Keep pure-Kova VT parser strictly experimental unless data justifies replacing libghostty-vt

## Acceptance Gates & Verification
- SDK conformance, upgrade compatibility, replay, and cancellation stress tests pass
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.core.VtEngineSelection`
- `x.terminal.core.TerminalSessionSdk`
- `x.terminal.core.verify_ghostty_default_preserved`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

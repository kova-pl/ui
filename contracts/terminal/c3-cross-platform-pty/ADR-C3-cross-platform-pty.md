# ADR-C3: implement Linux PTY, Windows ConPTY, and owner-bound input encoders (KOV-1004)

## Context & Scope
Extend PTY runtime to Linux epoll/kqueue and Windows ConPTY overlapped I/O, binding libghostty key/mouse/focus/paste encoders to the session owner with UTF-8, bracketed paste, and TERM/terminfo checks.

### Implementation Scope
- Implement Linux POSIX PTY and Windows ConPTY resize/exit adapters
- Co-locate libghostty key/mouse/focus/paste encoders with VT mode snapshot owner

## Acceptance Gates & Verification
- Random chunking and resize across macOS/Linux/Windows drop 0 bytes and emit 0 duplicate replies
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.core.PtyBackendPlatform`
- `x.terminal.core.InputEncoderOwner`
- `x.terminal.core.verify_encoder_owner_sync`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-W3: implement opt-in OSC 133/633 shell integration and Warp-style block index (KOV-1006)

## Context & Scope
Parse verifiable OSC 133/633 prompt/command markers into an out-of-band block index anchored by byte sequence IDs; never guess boundaries from prompt text and fall back cleanly to raw terminal on SSH/alt-screen.

### Implementation Scope
- Index OSC 133/633 prompt/command/exit/cwd metadata separately from raw VT state
- Fall back cleanly to raw terminal when shell signals are absent, over SSH, or in alternate screen

## Acceptance Gates & Verification
- Bash/zsh/fish, multiline, non-zero exit, async prompt, and vim/tmux fixtures verified
- Never guesses command boundaries from prompt text or mutates raw VT output

## Affected APIs & Regression Boundaries
- `x.terminal.workbench.BlockBoundarySource`
- `x.terminal.workbench.CommandBlockRecord`
- `x.terminal.workbench.verify_no_prompt_guessing`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

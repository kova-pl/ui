# ADR-C2: implement POSIX PTY, local shell lifecycle, and batched VT session actor (KOV-1000)

## Context & Scope
Implement macOS POSIX PTY (nonblocking I/O, partial writes, TIOCSWINSZ resize, child reap/cancel) driven by a single-owner session actor with bounded byte queues and backpressure ensuring zero dropped PTY bytes.

### Implementation Scope
- Nonblocking POSIX PTY read/write, partial write retry, TIOCSWINSZ resize, and child exit reaping
- Single-owner actor serializing libghostty-vt feeds with bounded byte queue and backpressure
- Explicit OSC/control effect policy; zero dropped PTY bytes while allowing frame coalescing

## Acceptance Gates & Verification
- Random chunk splitting produces identical VT state with 0 dropped bytes
- Continuous output never blocks UI thread and leaves 0 zombie processes on exit/kill/Ctrl-C

## Affected APIs & Regression Boundaries
- `x.terminal.core.PtyActorConfig`
- `x.terminal.core.verify_lossless_pty`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

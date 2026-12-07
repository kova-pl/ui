# ADR-C5: abstract PtyTransport for remote SSH connector and session broker (KOV-1012)

## Context & Scope
Decouple PtyTransport from VT state to support local PTY, system ssh / precompiled secure transport, and remote session brokers with explicit disconnect vs session-recovery semantics.

### Implementation Scope
- Abstract PtyTransport over local PTY, system ssh, and remote broker without home-grown SSH implementation
- Handle connect, resize, EOF, cancel, host-key auth, and raw fallback when remote block markers are absent

## Acceptance Gates & Verification
- Local and SSH transports run identical TUI suites with proper disconnect/auth failure handling
- Disconnect is never misrepresented as automatic session recovery

## Affected APIs & Regression Boundaries
- `x.terminal.core.TransportKind`
- `x.terminal.core.RemoteTransportSpec`
- `x.terminal.core.verify_transport_isolation`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

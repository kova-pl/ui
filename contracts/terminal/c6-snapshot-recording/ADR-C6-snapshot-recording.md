# ADR-C6: implement opt-in session recording, active-first snapshots, and incremental recovery (KOV-1016)

## Context & Scope
Add opt-in redacted event logs and versioned active-first / history-incremental libvt snapshots, clarifying visual-only recovery vs broker-backed live process persistence.

### Implementation Scope
- Default-off redacted event log with user-controlled deletion and quota enforcement
- Active-viewport-first snapshot restore with independent format versioning and corrupt/old rejection

## Acceptance Gates & Verification
- Large scrollback restores active frame first; corrupt/incompatible/unauthorized snapshots fail closed
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.core.SnapshotRestoreScope`
- `x.terminal.core.RecordingPrivacyPolicy`
- `x.terminal.core.verify_recording_opt_in`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

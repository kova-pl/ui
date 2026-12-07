# ADR-V3: optimize dirty-row snapshots, GPU staging ring, and DEC 2026 synchronized output (KOV-1005)

## Context & Scope
Implement global/row dirty flags, independent cursor/selection overlays, per-row generations, GPU staging ring, frame coalescing, and DEC 2026 synchronized output hold with timeout.

### Implementation Scope
- Separate PTY ingestion from GPU rendering with per-row generations and staging ring
- Implement DEC 2026 synchronized output hold with bounded timeout and zero idle frames

## Acceptance Gates & Verification
- Zero per-cell heap allocation and zero GPU lock waiting
- Dirty-row rendering matches full repaint pixel-for-pixel

## Affected APIs & Regression Boundaries
- `x.terminal.view.SyncOutputState`
- `x.terminal.view.DirtyRowRingConfig`
- `x.terminal.view.verify_sync_output_bounded`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

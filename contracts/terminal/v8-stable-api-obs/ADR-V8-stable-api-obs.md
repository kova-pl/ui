# ADR-V8: deliver stable TerminalView UiNode API, virtual accessibility, and redacted observability (KOV-1025)

## Context & Scope
Finalize TerminalView as a regular UiNode supporting multi-view/mirror input owners, on-demand virtual a11y, CDP row/selection/viewport queries, and redacted input-to-present telemetry.

### Implementation Scope
- Stabilize TerminalView UiNode API with multi-view mirror input ownership and UI SDK conformance
- Expose authorized CDP row/selection/viewport semantics while keeping sensitive text out of telemetry

## Acceptance Gates & Verification
- Hybrid native/drawn fixtures pass Agent click/type/read with 0 per-cell reactive nodes
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.view.TelemetryRedactionMode`
- `x.terminal.view.TerminalViewStableApi`
- `x.terminal.view.verify_zero_per_cell_reactive`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

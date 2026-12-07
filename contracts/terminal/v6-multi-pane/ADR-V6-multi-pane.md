# ADR-V6: support multi-pane terminals plus mobile and browser embeddable capability profiles (KOV-1017)

## Context & Scope
Share GPU device/atlas across independent pane grids, pause frame rendering for hidden panes while continuing PTY ingestion, and support browser libvt wasm + WebGPU/Canvas and mobile IME.

### Implementation Scope
- Share device/atlas across panes; hidden panes consume PTY bytes without submitting GPU frames
- Support Web libvt wasm + remote transport without linking native binaries

## Acceptance Gates & Verification
- Multi-pane resize, native control interleaving, and hidden-pane recovery verified
- Web target links 0 native libraries and declares capability boundaries

## Affected APIs & Regression Boundaries
- `x.terminal.view.PaneVisibilityState`
- `x.terminal.view.MultiPaneTargetConfig`
- `x.terminal.view.verify_hidden_pane_policy`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

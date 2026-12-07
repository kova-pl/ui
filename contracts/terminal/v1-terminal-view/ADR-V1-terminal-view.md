# ADR-V1: define TerminalView self-drawn UiNode and immutable dirty-row snapshot contract (KOV-997)

## Context & Scope
Define TerminalView as an ordinary @view/UiNode Canvas extension deriving cols/rows from monospace cell bounds, extracting immutable dirty-row buffers under short begin/end locks with zero per-cell UiNodes.

### Implementation Scope
- Expose TerminalView as an ordinary UiNode Canvas extension with zero GPU/FFI types in UI source
- Derive cols/rows from monospace cell metrics and coalesce resize events
- Extract immutable dirty-row buffers via short begin/end RenderState locks with zero per-cell UiNodes

## Acceptance Gates & Verification
- TerminalView composes cleanly alongside Row/Column/Input siblings with scroll/clip/focus
- Zero per-cell UiNode allocations and zero GPU/FFI leakage in Kova UI source

## Affected APIs & Regression Boundaries
- `x.terminal.view.TerminalViewProps`
- `x.terminal.view.compute_grid_cols`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

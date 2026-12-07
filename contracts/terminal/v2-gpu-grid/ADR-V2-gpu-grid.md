# ADR-V2: implement GPU character grid batching, glyph atlas, and minimal terminal input (KOV-1001)

## Context & Scope
Reuse keel-render/graphics/text for single-frame batched background rects, glyph instances, wide/combining characters, cursor, selection, and scissor clipping with shared GPU device across multiple terminals.

### Implementation Scope
- Batch background rects, styled glyph instances, cursor, and selection in one frame upload
- Support wide CJK characters, combining marks, ANSI colors, and scissor clipping
- Share GPU device and glyph atlas across two concurrent TerminalView components in one window

## Acceptance Gates & Verification
- Two terminal components share one GPU device with 0 per-cell heap allocations
- Input encoder routes through TerminalSession matching native UI event routing

## Affected APIs & Regression Boundaries
- `x.terminal.view.GridBatchUpload`
- `x.terminal.view.verify_zero_per_cell_alloc`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

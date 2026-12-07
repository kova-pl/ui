# ADR-C1: freeze libghostty-vt C ABI binding, precompiled artifact, and TerminalSession contract (KOV-996)

## Context & Scope
Pin libghostty-vt 1.x (candidate 1.0.2) C ABI headers/digests via native package, opaque handles, owner lifecycle, and UI-independent feed/resize/snapshot/encode/events TerminalSession contract.

### Implementation Scope
- Pin libghostty-vt 1.x (1.0.2) precompiled C ABI artifacts across Apple/Windows/Linux/Wasm
- Define UI-independent TerminalSession API: feed, resize, snapshot, encode, events
- Enforce opaque FFI handles, owner actor affinity, and zero Zig/Rust/C++ build during Kova builds

## Acceptance Gates & Verification
- Blank, ANSI, CSI, Unicode, and primary+alternate screen fixtures pass
- Kova clean build invokes 0 Zig/Rust/C++ compilers; FFI lifecycle negative cases fail closed

## Affected APIs & Regression Boundaries
- `x.terminal.core.LibVtArtifactPin`
- `x.terminal.core.VtOpaqueHandle`
- `x.terminal.core.validate_grid_size`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

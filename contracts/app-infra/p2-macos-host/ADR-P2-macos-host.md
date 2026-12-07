# ADR-P2: implement SDL3 macOS host adapter and embeddable AppKit SurfaceSlot (KOV-941)

## Context & Scope
Provide macOS SDL3 C ABI top-level window adapter alongside AppKit child NSView/CAMetalLayer embeddable SurfaceSlot without forcing full-window SDL ownership.

### Implementation Scope
- Implement SDL3 C ABI top-level window + MetalView adapter isolated from public API
- Support AppKit host child NSView/CAMetalLayer embedding for existing native windows
- Verify resize, backing scale transitions, and clean close without external source builds

## Acceptance Gates & Verification
- Both top-level SDL window and embedded AppKit child surface modes validated
- Resize, HiDPI scale, and close lifecycle remain leak-free and deterministic

## Affected APIs & Regression Boundaries
- `x.infra.platform.MacHostMode`
- `x.infra.platform.MacSurfaceBinding`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

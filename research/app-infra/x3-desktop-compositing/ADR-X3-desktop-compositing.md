# ADR-X3: benchmark desktop embedding compositing and event consistency across platforms (KOV-955)

## Context & Scope
Compare NSH native components, Flutter texture/hybrid composition, and native child views across clipping, overlap, scroll, VRAM, IME, and a11y to lock the default desktop embedding ADR.

### Implementation Scope
- Evaluate direct child surface vs shared texture composition across macOS, Windows, and Linux
- Document explicit fallback for unsupported stacking/clipping combinations

## Acceptance Gates & Verification
- Three-desktop capability matrix and default embedding strategy ADR finalized
- Unsupported features declare explicit fallback paths

## Affected APIs & Regression Boundaries
- `x.infra.research.CompositingChoice`
- `x.infra.research.DesktopEmbeddingMatrix`
- `x.infra.research.verify_embedding_adr`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

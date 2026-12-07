# ADR-G7: implement WGSL typed bind-group generation, pipeline cache, and safe shader hot-swap (KOV-982)

## Context & Scope
Generate Kova bind-group/struct layouts from WGSL with alignment/visibility checks, pipeline caching, shader epochs, and old-pipeline keepalive for in-flight frames.

### Implementation Scope
- Generate typed Kova bind-group layouts from WGSL and reject misaligned structs at compile time
- Hot-swap shaders with epoch-keyed pipeline cache while keeping old pipelines alive for active frames

## Acceptance Gates & Verification
- Misaligned WGSL layouts fail at compile time; single-shader edits refresh locally without stale pipeline UAF
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.graphics.ShaderEpochState`
- `x.infra.graphics.WgslBindingLayout`
- `x.infra.graphics.verify_alignment_and_epoch`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

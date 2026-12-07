# ADR-G2: wire wgpu-native surface, offscreen triangle readback, and shared host device (KOV-942)

## Context & Scope
Connect precompiled wgpu-native C ABI to macOS Metal layers and offscreen textures with one shared Device/Queue per host supporting multiple independent component textures.

### Implementation Scope
- Wire wgpu-native C ABI for Metal layer presentation and offscreen triangle readback
- Enforce single shared Device/Queue per host across multiple independent component textures
- Handle resize, submission/reclamation, and structured device-lost diagnostics

## Acceptance Gates & Verification
- Two independent textures share one host Device/Queue in the same window
- Offscreen triangle readback produces deterministic RGBA bytes with aligned pitch

## Affected APIs & Regression Boundaries
- `x.infra.graphics.SharedHostGpuContext`
- `x.infra.graphics.OffscreenReadbackSpec`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-H5: deliver honest snapshot evidence for mobile and hybrid native+drawn hosts (KOV-970)

## Context & Scope
Distinguish drawn-layer-only offscreen textures from full platform host composites including native controls, annotating capture kind, occlusion, and build epoch on existing CDP targets.

### Implementation Scope
- Tag offscreen drawn-layer captures separately from full composite snapshots containing native controls
- Include occlusion, unsupported-capability diagnostics, and build epoch on CDP targets

## Acceptance Gates & Verification
- Hybrid captures missing native controls are forbidden from claiming full-screen completeness
- Mobile and desktop snapshots align with semantic and hit regions

## Affected APIs & Regression Boundaries
- `x.infra.headless.HybridCaptureCompleteness`
- `x.infra.headless.HybridSnapshotMeta`
- `x.infra.headless.verify_no_missing_native_claim`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

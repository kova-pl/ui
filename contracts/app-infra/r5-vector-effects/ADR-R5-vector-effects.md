# ADR-R5: extend Kova 2D renderer with paths, transforms, gradients, shadows, and color conversion (KOV-967)

## Context & Scope
Add path tessellation/analytic shapes, affine transforms, linear/radial gradients, shadows, premultiplied alpha, and texture color conversions while keeping DisplayList verifiable and ShaderView-consistent.

### Implementation Scope
- Support paths, group transforms, gradients, drop shadows, and premultiplied color conversions
- Maintain DisplayList verifiability and ShaderView background->shader->children ordering

## Acceptance Gates & Verification
- Path, rounded clip, alpha, and group transform goldens pass
- ShaderView layer ordering remains unchanged

## Affected APIs & Regression Boundaries
- `x.infra.render.PathTessellationMode`
- `x.infra.render.VectorEffectSpec`
- `x.infra.render.verify_vector_display_list`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-U6: integrate ShaderView, Canvas uniforms, Web/mobile targets, and Relay reference app (KOV-977)

## Context & Scope
Preserve ShaderView background->shader->children, Canvas shader uniforms, ViewHIR wire semantics, and I-9 HTML/SSG/SSR/SPA while embedding self-drawn timeline/chart/JSON viewer in Relay without changing business code.

### Implementation Scope
- Preserve ShaderView ordering, Canvas uniforms, and I-9 Web HTML/SSG/SSR/SPA paths
- Embed self-drawn timeline, chart, and JSON viewer widgets in Relay without rewriting business structure

## Acceptance Gates & Verification
- Existing DSL source compatibility verified across native and Web builds
- Relay input, scroll, drag, menu, a11y, and capture tests pass

## Affected APIs & Regression Boundaries
- `x.infra.ui_drawn.RelayWidgetKind`
- `x.infra.ui_drawn.RelayAppIntegration`
- `x.infra.ui_drawn.verify_relay_source_compat`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

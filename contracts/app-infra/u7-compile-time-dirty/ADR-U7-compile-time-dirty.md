# ADR-U7: implement compile-time typed UI dependency analysis and incremental drawn updates (KOV-985)

## Context & Scope
Leverage @view/@state, ReactiveGraph, UiKey, ViewHIR, and KView for static subtree dirty-reason analysis and schema/props hot-swap compatibility without implicit control flow.

### Implementation Scope
- Analyze static @view/@state subtrees and dirty reasons without changing existing Kova UI source
- Verify localized paint counters and hot-swap schema compatibility

## Acceptance Gates & Verification
- Existing Kova UI source fixtures stay unchanged; paint counters confirm localized updates
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.ui_drawn.StaticDirtyClass`
- `x.infra.ui_drawn.TypedUiDepGraph`
- `x.infra.ui_drawn.verify_explicit_ownership_preserved`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

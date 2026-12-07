# ADR-T7: optimize text shaping/atlas caches, incremental edit layout, and monospace fast path (KOV-984)

## Context & Scope
Optimize glyph run reuse, LRU atlas eviction, shaping caches, incremental edits, and a shared-interface terminal monospace fast path while guarding CJK/emoji/complex-script goldens.

### Implementation Scope
- Optimize glyph run reuse, atlas eviction, shaping cache, and terminal monospace fast path
- Expose cache hit-rate, p50/p95 latency, and memory observability without regressing goldens

## Acceptance Gates & Verification
- CJK/emoji/complex-script correctness goldens remain regression-free
- p50/p95 and cache hit/memory budgets observed

## Affected APIs & Regression Boundaries
- `x.infra.text.TextFastPathKind`
- `x.infra.text.TextCacheBudget`
- `x.infra.text.verify_monospace_shared_iface`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

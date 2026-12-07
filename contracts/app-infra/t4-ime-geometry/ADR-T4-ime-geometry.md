# ADR-T4: unify text layout measurement, selection rects, and IME candidate geometry (KOV-960)

## Context & Scope
Unify Text, Input, and self-drawn text measurement, caret hit-testing, selection rects, and IME composition ranges with cache invalidation keyed by font, DPI, locale, and width.

### Implementation Scope
- Shared measure/shape, caret hit, selection rects, and IME composition candidate box
- Invalidate text caches deterministically on font, DPI, locale, or width change

## Acceptance Gates & Verification
- CJK/English IME, emoji grapheme caret, Bidi cursor, and scrolled candidate coords match across native and self-drawn
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.text.ImeGeometryState`
- `x.infra.text.CompositionRangeBox`
- `x.infra.text.verify_ime_geometry_sync`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

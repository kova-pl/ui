# ADR-T2: integrate precompiled HarfBuzz and FreeType C ABI bindings with glyph atlas (KOV-944)

## Context & Scope
Wire precompiled HarfBuzz shaping and FreeType rasterization via C ABI with owner lifecycle, missing-glyph fallback diagnostics, and size/scale-keyed glyph atlas uploads.

### Implementation Scope
- Bind precompiled HarfBuzz and FreeType C ABI with explicit resource owner lifecycle
- Support Latin + baseline CJK shaping, ligature clusters, and missing-glyph diagnostics
- Manage DPI/size-keyed glyph atlas packing and upload descriptors

## Acceptance Gates & Verification
- Latin and basic CJK shaping, ligatures, and cluster mapping pass golden tests
- Zero third-party source compilation triggered during build or test

## Affected APIs & Regression Boundaries
- `x.infra.text.GlyphAtlasKey`
- `x.infra.text.GlyphAtlasRegion`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

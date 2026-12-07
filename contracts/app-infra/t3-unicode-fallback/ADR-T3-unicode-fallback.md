# ADR-T3: implement system font discovery, CJK fallback, and Unicode UAX #9/#14/#29 analysis (KOV-952)

## Context & Scope
Add CoreText/DirectWrite/Fontconfig discovery backends, UAX #9 Bidi, UAX #14 line breaking, UAX #29 grapheme clusters, and script-based CJK fallback shared with TextInputClient.

### Implementation Scope
- CoreText, DirectWrite, and Fontconfig system font discovery with CJK fallback chains
- UAX #9 Bidi, UAX #14 line break, and UAX #29 grapheme boundaries shared with TextInputClient

## Acceptance Gates & Verification
- Mixed Latin/CJK/RTL golden layouts pass with deterministic cluster mapping
- System font variance documented across platforms

## Affected APIs & Regression Boundaries
- `x.infra.text.FontDiscoveryBackend`
- `x.infra.text.UnicodeAnalysisSpec`
- `x.infra.text.verify_uax_compliance`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

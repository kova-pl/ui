# ADR-T5: support complex scripts, color emoji ZWJ sequences, RTL selection, and edit parity (KOV-968)

## Context & Scope
Add emoji ZWJ/variation-selector shaping, Arabic/Devanagari complex scripts, RTL selection, color glyph atlas budget, and grapheme-aligned editing without duplicating TextInputClient.

### Implementation Scope
- Handle emoji ZWJ, variation selectors, CJK/Arabic/Hindi complex shaping, and color glyph caches
- Align caret movement and RTL selection strictly on UAX #29 grapheme boundaries

## Acceptance Gates & Verification
- Mixed CJK/Japanese/Arabic/Hindi/emoji golden cases pass
- Caret and selection never split inside grapheme clusters

## Affected APIs & Regression Boundaries
- `x.infra.text.ScriptDirectionKind`
- `x.infra.text.ColorEmojiRunSpec`
- `x.infra.text.verify_grapheme_caret_bounds`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

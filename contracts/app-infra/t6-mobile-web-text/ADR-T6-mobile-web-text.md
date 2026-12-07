# ADR-T6: implement mobile system font discovery and Web DOM/Canvas text metrics bridge (KOV-976)

## Context & Scope
Support iOS/Android system font loading and licensing while preserving native Web DOM text semantics and explicitly declaring Canvas vs native metric tolerances and late-load handling.

### Implementation Scope
- Discover and license-check iOS/Android system fonts with late-load and missing-glyph handling
- Preserve Web DOM native text semantics without bundling native font libraries on Web

## Acceptance Gates & Verification
- Cross-target layout tolerances and font resource reclamation verified
- Web build includes 0 native font binaries

## Affected APIs & Regression Boundaries
- `x.infra.text.WebTextMode`
- `x.infra.text.CrossTargetFontBridge`
- `x.infra.text.verify_web_dom_text_preserved`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

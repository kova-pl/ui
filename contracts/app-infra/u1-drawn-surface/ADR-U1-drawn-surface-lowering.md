# ADR-U1: x.ui Self-Drawn Component Contract & ViewHIR/KView Lowering (KOV-937)

## Decision
- Keep `@view` / `@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` as the single UI programming model.
- Expose `DrawSurface(props)` as an ordinary `UiNode` factory backed by `PrimitiveKind.Canvas` (wire tag `6`), with append-only extension tags (`8` for DrawSurfaceExt, `9` for SubtreeBoundaryExt).
- Preserve `ShaderView`'s `background -> shader -> children` ordering and leave native-control, Web HTML/SSG/SSR/SPA, and sim/TUI backends untouched.

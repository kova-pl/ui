# ADR-T1: Text Measurement, ShapedRun, and Font Resource Contract (KOV-936)

## Decision
- `x.infra.text` defines a single shared measurement/shaping contract consumed by both UI layout (`x.ui.text_layout` Text/Input) and `keel-render` paint passes.
- Logical coordinates are canonical across layout and hit-testing; device pixels are derived deterministically via `dpi_scale` quantized to Q16.16 in `TextCacheKey`.
- Bundled V1 test fonts require an explicit open license (`OFL-1.1`, `Apache-2.0`, or `MIT`).

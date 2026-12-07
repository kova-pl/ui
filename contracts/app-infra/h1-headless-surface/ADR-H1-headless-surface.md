# ADR-H1: Headless Surface, Controllable Clock, and Pixel Provenance Contract (KOV-938)

## Decision
- Strictly separate `SimSemantic`, `GpuOffscreen`, `SoftwareReference`, and `RealNativeWindow` capture kinds.
- Reuse existing `x.ui.UiClock`, `KView`, and Agent Bridge schemas (`kova.ui.evidence.v1.schema.json`); do not rewrite CDP.
- Fail closed if any headless/sim/offscreen capture claims `claimed_as_real_native = true`, if a headless surface attempts to own an OS window, or if GPU offscreen pixels are unavailable.

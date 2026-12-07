# ADR-U4: unify inverse-transform hit testing, virtual accessibility, and cross-host conformance (KOV-961)

## Context & Scope
Implement parent transform/clip inverse hit-testing, capture/target/bubble event routing, virtual accessibility, and CDP conformance across native+drawn, full self-drawn, and sim hosts.

### Implementation Scope
- Inverse-transform hit testing respecting parent clip and capture/target/bubble protocol
- Virtual accessibility and CDP event parity ensuring Canvas never swallows native control events

## Acceptance Gates & Verification
- Identical @view fixture passes event traces across native+drawn, self-drawn, and sim hosts
- Scroll, overlay, drag, keyboard, IME, and a11y conformance verified

## Affected APIs & Regression Boundaries
- `x.infra.ui_drawn.ConformanceHostKind`
- `x.infra.ui_drawn.InverseHitRouter`
- `x.infra.ui_drawn.verify_cross_host_parity`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

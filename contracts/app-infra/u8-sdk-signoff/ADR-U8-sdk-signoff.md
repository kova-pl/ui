# ADR-U8: complete hybrid self-drawn component SDK, Relay/Terminal demos, and all-host signoff (KOV-993)

## Context & Scope
Finalize documented builder/typed-props/measure/paint/event/focus/a11y/owner SDK with Relay charts, terminal components, native controls, Web/TUI/sim parity, and zero mandatory GPU/FFI for third-party authors.

### Implementation Scope
- Publish documented pure-Kova component SDK requiring zero GPU/FFI code from widget authors
- Sign off native<->drawn<->native interaction parity across desktop, Web, TUI, and sim

## Acceptance Gates & Verification
- Third-party widgets build in pure Kova with 0 FFI boilerplate
- All-host interaction and evidence parity verified

## Affected APIs & Regression Boundaries
- `x.infra.ui_drawn.SdkSignoffStatus`
- `x.infra.ui_drawn.HybridComponentSdk`
- `x.infra.ui_drawn.verify_third_party_pure_kova`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

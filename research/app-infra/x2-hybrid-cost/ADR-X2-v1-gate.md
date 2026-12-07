# ADR-X2: benchmark precompiled dependency build cost and hybrid vertical-slice gate (KOV-947)

## Context & Scope
Measure clean-build zero-foreign-compilation timings, link/startup overhead, and native Input + self-drawn Chart + overlay/scroll/focus interaction against NSH/GPUI and Flutter platform views to define the V1 exit gate.

### Implementation Scope
- Verify clean build executes 0 foreign compilation steps and record link/startup/bundle metrics
- Compare native Input + self-drawn Chart + overlay/scroll/focus against NSH/GPUI and Flutter platform views
- Separate prototype evidence from production readiness and formalize V1 exit gate

## Acceptance Gates & Verification
- Toolchain, ABI, build duration, bundle size, and failure cases recorded reproducibly
- Prototype artifacts explicitly distinguished from production release claims

## Affected APIs & Regression Boundaries
- `x.infra.research.V1CostMeasurement`
- `x.infra.research.evaluate_v1_gate`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

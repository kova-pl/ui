# ADR-H3: implement headless GPU/software fallback and deterministic fixture replay (KOV-954)

## Context & Scope
Pin fonts, resolution, DPI, virtual clock, RNG seed, and input traces with explicit GPU vendor tolerances and honest software fallback reusing KOV-626.

### Implementation Scope
- Pin font set, viewport, DPI, virtual clock, seed, and input trace for reproducible replay
- Fail closed when software fallback cannot emulate an unsupported GPU shader effect

## Acceptance Gates & Verification
- Same-build replay yields identical semantics and pixels within declared vendor tolerance
- GPU-less runners pass baseline primitive scenes cleanly

## Affected APIs & Regression Boundaries
- `x.infra.headless.ReplayDeterminismState`
- `x.infra.headless.DeterministicReplaySpec`
- `x.infra.headless.verify_replay_tolerance`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

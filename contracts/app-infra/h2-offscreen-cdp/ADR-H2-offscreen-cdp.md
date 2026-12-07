# ADR-H2: connect real offscreen pixel capture to existing CDP target and input routing (KOV-946)

## Context & Scope
Bridge keel-graphics offscreen readback pixels into the existing KOV-607/610/615 CDP target with frame/build epoch binding and normal synthetic input routing without spawning a second CDP server.

### Implementation Scope
- Output real offscreen GPU readback pixels bound to build_epoch and frame_seq
- Attach to existing CDP target (KOV-607/610/615) without introducing a second CDP server
- Route synthetic click/drag through normal UI event handlers updating the same reactive state

## Acceptance Gates & Verification
- Same scene renders identically across live and offscreen paths with epoch-bound captures
- Synthetic click/drag updates the same reactive state as real pointer input

## Affected APIs & Regression Boundaries
- `x.infra.headless.OffscreenCdpFrame`
- `x.infra.headless.validate_cdp_bridge`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

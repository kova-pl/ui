# ADR-P5: deliver iOS UIKit and Android View mobile hosts with embeddable SurfaceSlot (KOV-965)

## Context & Scope
Adapt UIKit and Android View native handles, multitouch, rotation, safe area, background/foreground transitions, and surface suspension reusing existing mobile hosts.

### Implementation Scope
- Adapt UIKit and Android View handles with safe area, rotation, multitouch, and surface suspend
- Keep native Input and GPU Chart coexisting cleanly across background/foreground resume

## Acceptance Gates & Verification
- Rotation and background/foreground transitions leak zero GPU or host resources
- Platform build and signing constraints documented clearly

## Affected APIs & Regression Boundaries
- `x.infra.platform.MobileLifecycleState`
- `x.infra.platform.MobileSurfaceSlot`
- `x.infra.platform.verify_mobile_suspend_resume`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

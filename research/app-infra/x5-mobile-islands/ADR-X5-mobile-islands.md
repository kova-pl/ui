# ADR-X5: study mobile native control islands, compositing limits, and accessibility (KOV-971)

## Context & Scope
Compare NSH native components, Flutter platform views, and Qt Quick embedding on iOS/Android for native Input + GPU Chart scroll/overlay/IME/a11y, marking untested hardware explicitly.

### Implementation Scope
- Compare iOS/Android native island compositing, texture copies, IME, permissions, and a11y
- Mark hardware-unverified cells explicitly without fabricating device measurements

## Acceptance Gates & Verification
- Capability matrix and mobile host ADR delivered with explicit hardware verification flags
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.research.HardwareEvidenceState`
- `x.infra.research.MobileIslandStudy`
- `x.infra.research.verify_honest_device_status`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

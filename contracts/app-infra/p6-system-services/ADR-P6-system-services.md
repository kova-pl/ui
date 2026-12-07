# ADR-P6: implement system services, native accessibility bridge, and capability declarations (KOV-973)

## Context & Scope
Wire menus, file dialogs, clipboard, drag-and-drop, IME, and VoiceOver/TalkBack accessibility bridge reusing KOV-15 virtual a11y projection with explicit unsupported-capability errors.

### Implementation Scope
- Reuse KOV-15 virtual accessibility projection for VoiceOver/TalkBack focus, roles, and actions
- Preserve platform props and escape hatches while rejecting unsupported native capabilities

## Acceptance Gates & Verification
- Focus, roles, and actions validated via accessibility bridge contract
- Unsupported platform capabilities fail closed with structured diagnostics

## Affected APIs & Regression Boundaries
- `x.infra.platform.SystemServiceCap`
- `x.infra.platform.AccessibilityBridgeSpec`
- `x.infra.platform.verify_a11y_capability`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

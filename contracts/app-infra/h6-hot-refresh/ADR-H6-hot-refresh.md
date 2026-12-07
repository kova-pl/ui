# ADR-H6: implement safe hot refresh with GPU resource keepalive and IME state migration (KOV-978)

## Context & Scope
Integrate KOV-344/372/619 refresh epochs to preserve window/device/atlas and compatible keyed state, drain pending GPU completions/callbacks safely, and protect active IME preedit.

### Implementation Scope
- Preserve window, GPU device, glyph atlas, and compatible keyed state across hot refresh epochs
- Invalidate stale callbacks/handles, trigger explicit rebuild on incompatible schema, and preserve IME preedit

## Acceptance Gates & Verification
- Compatible edits preserve state and GPU resources; incompatible edits trigger clean rebuild
- Old callbacks/handles fail closed and frame identity never mismatches

## Affected APIs & Regression Boundaries
- `x.infra.headless.RefreshMigrationMode`
- `x.infra.headless.HotRefreshEpochGuard`
- `x.infra.headless.verify_hot_refresh_safety`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

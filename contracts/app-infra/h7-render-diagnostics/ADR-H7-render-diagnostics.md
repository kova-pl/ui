# ADR-H7: deliver production component-level render diagnostics and redacted Agent semantic bridge (KOV-986)

## Context & Scope
Reuse I-2 and CDP for on-demand node/source/frame identity, paint invalidation, GPU timing, memory, native-island/terminal virtual children, and redacted structured errors without full-tree scanning.

### Implementation Scope
- Provide on-demand node/source/frame identity, paint invalidation, and GPU timing without full-tree scans
- Redact sensitive user/terminal fields by default in Agent diagnostic payloads

## Acceptance Gates & Verification
- Low-overhead slow-node explanation and screenshot/hit/semantic parity verified with redaction
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.headless.DiagnosticScopeMode`
- `x.infra.headless.ComponentRenderDiag`
- `x.infra.headless.verify_on_demand_and_redacted`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-W7: deliver opt-in Agent structured command session API with explicit permissions and audit (KOV-1022)

## Context & Scope
Provide opt-in submit_request, block lifecycle, output-by-id, interrupt, await-exit, and snapshot APIs gated by explicit permissions, verifiable shell hooks, and zero automatic submission from untrusted output.

### Implementation Scope
- Expose submit/block/read-by-id/interrupt/await-exit/snapshot with explicit permission checks
- Prevent untrusted terminal output from authorizing tool actions; disable automatic submission by default

## Acceptance Gates & Verification
- Agent tracks command exit codes with raw fallback, cancellation, and privacy/permission negative tests
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.workbench.CommandApprovalPolicy`
- `x.terminal.workbench.StructuredSessionApi`
- `x.terminal.workbench.verify_untrusted_output_gated`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

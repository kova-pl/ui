# ADR-B6: conduct terminal security, accessibility, and Agent CDP evidence audit (KOV-1019)

## Context & Scope
Audit escape sequences, OSC 52/8, forged shell metadata, oversized images, secret prompts, PTY child isolation, and CDP semantic terminal viewports distinguishing native input from Agent actions.

### Implementation Scope
- Threat-model OSC 52/8, forged shell boundaries, oversized images, secret prompts, and PTY isolation
- Ensure diagnostic logs exclude commands/output/secrets by default and recording requires explicit consent

## Acceptance Gates & Verification
- Fuzz, access-control, a11y, and Agent CDP provenance tests pass with zero secret leakage
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.research.ActorInputProvenance`
- `x.terminal.research.TerminalThreatAudit`
- `x.terminal.research.verify_secret_redaction_default`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

# ADR-X8: deliver V1-V4 architecture verdict, gap inventory, and data-driven maintenance retrospective (KOV-995)

## Context & Scope
Synthesize platform, text, compositing, ABI, rendering, and Agent evidence across V1-V4, explicitly flagging unimplemented gaps and proposing the next roadmap without forced dependency rewrites.

### Implementation Scope
- Synthesize V1-V4 evidence across all 8 App Infra tracks with reproducible fixture/version pins
- Explicitly document remaining gaps and keep V4 free of forced dependency rewrites

## Acceptance Gates & Verification
- Complete retrospective report, fixtures, versions, and reproduction commands verified
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.infra.research.VerdictStatus`
- `x.infra.research.V1ToV4ArchitectureVerdict`
- `x.infra.research.verify_gaps_honestly_flagged`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

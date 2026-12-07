# ADR-B4: run protocol compatibility, differential fuzzing, and Warp block fallback study (KOV-1011)

## Context & Scope
Test vttest, real shell/TUI, random chunking, Kitty keyboard, OSC 133/633, DEC 2026, malformed/overlong escapes, and malicious shell integration to produce crash-free fuzz corpus and security ADR.

### Implementation Scope
- Differential corpus covering vttest, Kitty keyboard, OSC 133/633, DEC 2026, and malformed sequences
- Verify malicious shell integration and clipboard/image limit defenses

## Acceptance Gates & Verification
- Zero crashes across fuzz corpus and complete unsupported-feature matrix documented
- Zero implicit foreign compiler invocations and zero UI semantic regression

## Affected APIs & Regression Boundaries
- `x.terminal.research.FuzzCorpusVerdict`
- `x.terminal.research.ProtocolFuzzSuite`
- `x.terminal.research.verify_fuzz_crash_free`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

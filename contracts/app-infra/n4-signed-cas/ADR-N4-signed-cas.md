# ADR-N4: implement signed native package CAS, cross-worktree dedup, and offline builds (KOV-956)

## Context & Scope
Reuse I-8 signatures/lock/CAS for atomic download/extract, cross-worktree deduplication locks, offline mirror fallback, revocation, and separated debug symbols.

### Implementation Scope
- Atomic download/extract with cross-worktree file locking and digest deduplication
- Support offline cache builds, mirrors, key revocation, and split debug symbols

## Acceptance Gates & Verification
- Dual worktrees sharing a digest download the artifact exactly once
- Offline build succeeds on cache hit; tampered artifacts fail closed

## Affected APIs & Regression Boundaries
- `x.infra.native.CasOfflineState`
- `x.infra.native.SharedCasConfig`
- `x.infra.native.verify_signed_cas_policy`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

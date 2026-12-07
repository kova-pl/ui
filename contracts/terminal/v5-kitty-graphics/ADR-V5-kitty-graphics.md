# ADR-V5: support Kitty graphics protocol, complex terminal text, and inline image layers (KOV-1013)

## Context & Scope
Integrate libvt image metadata/generation, async decode/upload with memory/size caps, keel-text CJK/emoji/opt-in ligatures preserving monospace cell columns, and cursor/selection/image z-order.

### Implementation Scope
- Decode and upload Kitty graphics asynchronously with strict dimension and VRAM quotas
- Combine keel-text fallback, wide CJK, emoji, and opt-in ligatures while preserving cell grid alignment

## Acceptance Gates & Verification
- Kitty image fixtures, wide/combining chars, partial updates, and GPU cleanup pass
- Oversized untrusted oversized images are rejected fail-closed

## Affected APIs & Regression Boundaries
- `x.terminal.view.InlineImagePolicy`
- `x.terminal.view.KittyGraphicsBudget`
- `x.terminal.view.verify_image_quota_defense`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

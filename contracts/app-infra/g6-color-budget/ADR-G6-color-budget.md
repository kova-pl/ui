# ADR-G6: implement GPU memory budgets, sRGB/linear color management, and mobile loss lifecycle (KOV-974)

## Context & Scope
Enforce texture formats, sRGB/linear color spaces, DPI scaling, GPU memory budgets, background suspend/recreate, error scopes, and capability-gated HDR/MSAA.

### Implementation Scope
- Manage sRGB/linear color formats, capability-gated HDR/MSAA, and GPU error scopes
- Reclaim and rebuild GPU allocations cleanly across low-memory and mobile background suspend

## Acceptance Gates & Verification
- Low-memory and background resume tests reclaim resources with zero leaks
- Color golden tolerance report generated

## Affected APIs & Regression Boundaries
- `x.infra.graphics.ColorSpaceKind`
- `x.infra.graphics.MobileGpuBudgetPolicy`
- `x.infra.graphics.verify_color_and_budget`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

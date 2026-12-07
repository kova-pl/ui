# ADR-G5: deliver mobile WebGPU native and browser JS WebGPU independent backends (KOV-966)

## Context & Scope
Validate mobile WebGPU adapters and surface lifecycles alongside an independent browser JS WebGPU backend with zero native binary linking on Web and visible degraded fallback.

### Implementation Scope
- Support mobile native WebGPU adapters and browser JS WebGPU without native Wasm dynamic linking
- Preserve standard Web HTML rendering path and emit visible degradation when GPU is unavailable

## Acceptance Gates & Verification
- Identical GPU demo runs across desktop/mobile/browser capability profiles
- Web bundle contains 0 native binaries and degrades visibly without WebGPU

## Affected APIs & Regression Boundaries
- `x.infra.graphics.GpuBackendTarget`
- `x.infra.graphics.CrossTargetGpuProfile`
- `x.infra.graphics.verify_web_no_native_bin`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

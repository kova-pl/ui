# ADR-N2: deliver macOS arm64 precompiled dependencies and zero-foreign-compiler smoke (KOV-940)

## Context & Scope
Lock SDL3, wgpu-native, HarfBuzz, and FreeType precompiled headers/libs for macOS arm64 with KOV-35 header bindings, Apple framework linking, debug symbol distribution, and clean-runner smoke verification.

### Implementation Scope
- Lock macOS arm64 precompiled SDL3, wgpu-native, HarfBuzz, and FreeType headers + libraries
- Reuse KOV-35 hermetic C header import and Apple system framework link descriptors
- Verify 4-library symbol/layout probes and dSYM attachment on clean runner with zero cargo/cmake/clang build steps

## Acceptance Gates & Verification
- Clean runner executes with Kova toolchain + platform linker/SDK only (0 foreign compiler calls)
- All 4 libraries pass ABI layout and symbol probes
- Missing package produces actionable fail-closed diagnostic

## Affected APIs & Regression Boundaries
- `x.infra.native.PrecompiledLibSmoke`
- `x.infra.native.verify_zero_foreign_compilers`

## Architectural Invariants
- **Kova First / C ABI Only / Binary Dependency First**: Zero implicit Cargo/Zig/CMake/C++ builds during normal Kova development.
- **UI Semantic Preservation**: Existing `@view`/`@state`, `UiNode`, `Rx`, `Style`, `events`, and `a11y` semantics remain unchanged.

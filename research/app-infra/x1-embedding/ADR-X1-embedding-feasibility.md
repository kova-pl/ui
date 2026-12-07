# ADR-X1: SDL3, Native Host Child Surface, and wgpu-native Embedding Feasibility (KOV-939)

## 1. Objective
Evaluate top-level SDL3 windows vs embedded child surface/texture hosting inside existing AppKit, Win32, and GTK4 hosts (referencing NSH `AppView` and `NativeComponent`), documenting ownership, z-order/clipping/IME limits, min OS, and precompiled binary availability.

## 2. Key Findings & Native Window Stacking Limits (Airspace)
1. **macOS (V1 Target)**: Layer-backed `NSView` + `CAMetalLayer` integrates cleanly with `wgpu-native` Metal surfaces alongside native `NSTextField` siblings while preserving `NSTextInputClient` IME. All V1 dependencies (`SDL3`, `wgpu-native`, `HarfBuzz`, `FreeType`) have precompiled arm64 macOS artifacts.
2. **Windows (V2 Target)**: Raw child `HWND` suffers from Win32 airspace (always-on-top clipping over transparent siblings). V2 must use DirectComposition visuals or offscreen DX12 texture handoff for embedded `SurfaceSlot`.
3. **Linux GTK4 (V2 Target)**: Raw Wayland subsurfaces cannot be arbitrarily clipped by GTK rounded corners or overlays. V2 should prefer offscreen GPU texture export (`GdkTexture` / DMA-BUF) for seamless z-order composition.
4. **Shared GPU Device**: Regardless of top-level SDL3 vs embedded native host, all `SurfaceSlot` instances share one `wgpu-native` `Device` and glyph atlas to avoid duplicate pipeline/VRAM overhead.

## 3. Decision for V1 & V2
- **V1 (macOS arm64)**: Ship `SurfaceSlotKind.TopLevelDefault` (SDL3) and `SurfaceSlotKind.EmbeddedAppKit` (`CAMetalLayer` child `NSView`), both feeding a shared `wgpu-native` `Device`.
- **V2 (Linux / Windows)**: Implement `EmbeddedWin32` (DirectComposition) and `EmbeddedGtk` (offscreen texture handoff) behind the same `x.infra.platform.SurfaceSlot` contract without exposing SDL or OS handle types to `x.ui`.

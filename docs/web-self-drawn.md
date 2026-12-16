# Web Self-Drawn Architecture & Frozen `kova:web_pal` v1 Contract (`KOV-1612`)

- **Status**: Accepted & Frozen (`W0-1` Gate)
- **Date**: 2026-12-14
- **Linear Issue**: `KOV-1612` (`P-KOV-175` — Kova UI Web Self-Drawn, Milestone `W0`)
- **Normative Artifacts**:
  - Schema: [`contracts/web-drawn/web-pal-v1.schema.json`](../contracts/web-drawn/web-pal-v1.schema.json)
  - Manifest: [`contracts/web-drawn/web-pal-v1.json`](../contracts/web-drawn/web-pal-v1.json)
  - Validators: [`scripts/check_web_pal_contract.py`](../scripts/check_web_pal_contract.py), [`tests/wasm/test_web_pal_contract.mjs`](../tests/wasm/test_web_pal_contract.mjs)
- **Related Decisions**: `KOV-1611` (`x.ui.text_shaper` layered fast/slow shaping), `KOV-1620` (Skia-lite `x.ui.paint` & `TAPE_FLAG_FAST_*`), `KOV-1664` (`x.ui.paragraph_shaper`), `KOV-1681`–`KOV-1689` (`DrawnComponentInstance`, `RetainedRecordingArena`, `IndependentScrollDomain`, `IncrementalDifferentialOracle`)

## 1. Context & W0-1 Freeze Scope

Conventional self-drawn WebAssembly UI toolkits (early Flutter CanvasKit, Qt for WebAssembly, Avalonia Wasm) regularly suffer 15-second to 2-minute cold first-paint latencies over mobile and cross-region networks. That cliff comes from two payload black holes rather than Wasm execution speed:

1. **Monolithic native rendering/text engines compiled into `.wasm`**: bundling Skia, HarfBuzz, FreeType, ICU data tables, `libpng`/`libwebp`, and heavy polygon tessellators bloats compressed `.wasm` payloads to `3–12 MB`.
2. **Eager CJK/Emoji font downloads**: bypassing the DOM often forces `8–16 MB` `.ttf`/`.woff2` downloads before rendering Chinese, Japanese, Korean, or Emoji glyphs.

Following `P-KOV-166` (De-C++ Wave 2), `kova-pl/ui` already executes its entire three-spine engine—**Spine 1** (`x.ui.paragraph_shaper`, `x.ui.text_shaper`, Pure-Kova UAX #9/#14/#29 tables), **Spine 2** (`x.ui.paint`, 31-opcode `RenderTape`, single-pass analytical Bézier-AABB damage, 16×16 CSR `hit_test`, 3-band ring-scrolled `MonoGrid`), and **Spine 3** (`SceneCore`, `DrawnComponentInstance`, `VirtualAxSubtree`, `InputImeRouter`)—in **100% Pure Kova** (`x/**`), alongside zero-dependency browser ESM modules in `@kova-pl/ui-web-runtime` (`web/runtime/`).

This document freezes the **W0-1 boundary contract** for the `wasm32-unknown-unknown` self-drawn Web target:

- **Zero mutation to frozen C11 Host ABI v1**: `include/kova/ffi/kova_ui_host_abi.h` remains SHA-256-locked at `ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702`, and native C/C++ LOC ratchets in `scripts/decpp_budget.json` remain untouched (`<= 5,800` total native LOC, `0` `src/ui`, `0` `ICU`, `0` `yyjson`).
- **Architectural Golden Rule**: *100% of structure, layout geometry, reactive scheduling, text line-breaking/caching, hit-testing, and interaction state machines execute in Pure-Kova Wasm; heavy glyph rasterization, hardware GPU composition, image decoding, OS IME candidate windows, clipboard, and screen-reader bridges delegate 100% to native browser APIs across the thin `"kova:web_pal"` import namespace.*

## 2. Frozen `kova:web_pal` v1 Wasm ABI Specification

### 2.1 Freestanding Target & Namespace Isolation

- **Compilation target**: `wasm32-unknown-unknown` (`abi_version = 1`), freestanding, little-endian 32-bit linear addressing.
- **Permitted import namespaces**:
  - `"kova:web_pal"`: the 35 self-drawn host PAL imports across five orthogonal families (`surface`, `clock_vsync`, `input_ime_transfer`, `font_text`, `virtual_ax`).
  - `"kova:ui"`: optional companion namespace exclusively for existing HTML island escape hatches (`kova_ui_hatch_{acquire,resolve,release}` in `web/runtime/kova-ui-hatch.c` and `kova-ui-resume.mjs`).
- **Forbidden import namespaces**: `"env"`, `"wasi_snapshot_preview1"`, `"wasi_unstable"`, and `"emscripten"`. Desktop POSIX/Win32 PAL symbols (`kova_pal_tty_*`, `kova_pal_net_*`, `kova_pal_proc_*`, `kova_pal_fs_*`, `kova_pal_dynlib_*`) MUST NOT be linked into self-drawn Web artifacts.
- **Permitted Wasm value types**: strictly MVP scalar value types `i32`, `i64`, `f32`, and `f64` (plus empty `[]` result for `void`). Pointers (`ptr`) and byte/element counts (`len`, `cap`, `count`) pass as unsigned 32-bit values encoded in `i32` (`ptr >>> 0` in JS).

### 2.2 Linear-Memory `(ptr, len)` Lifetime & `memory.grow` Safety Rules

Any allocation inside Pure-Kova Wasm can execute `memory.grow`, immediately detaching the prior `WebAssembly.Memory.prototype.buffer` `ArrayBuffer` in JavaScript. To eliminate `TypeError: Cannot perform %TypedArray%.prototype.set on a detached ArrayBuffer` and ABA handle hazards:

1. **No Cached TypedArray Views (`forbid_cached_typed_array_views = true`)**: JS host modules MUST NEVER store `Uint8Array`, `Float32Array`, or `DataView` instances across Wasm calls, `await` points, or callbacks. Every memory read or write resolves `wasmMemory.buffer` fresh at the exact moment of access.
2. **No Re-Entrant Wasm Allocation (`forbid_reentrant_wasm_alloc = true`)**: Every `"kova:web_pal"` import is non-blocking (`blocking = false`) and MUST NEVER call back into `kova_pal_calloc`, `kova_pal_free`, or any mutating Wasm export (`reentrant_into_wasm = false`).
3. **Two Explicit Slice Lifetime Modes**:
   - `transient_borrow_during_call`: Wasm owns `(ptr, len)`. The slice is valid strictly for the synchronous host call frame (`web_pal_surface_submit_tape`, `web_pal_transfer_write`, `web_pal_vax_sync_tree`, UTF-8 family/text inputs). The host consumes or copies the bytes before returning.
   - `caller_allocated_out_buf`: Variable-sized or asynchronous host outputs (`web_pal_transfer_poll` -> `web_pal_transfer_copy`, `web_pal_image_poll`, `web_pal_font_query_grid_metrics`, `web_pal_font_shape_complex_span`) remain in JS ticket storage until Wasm allocates destination capacity (potentially triggering `memory.grow`) and passes `(dst_ptr, dst_cap)` to copy synchronously into the freshly grown `memory.buffer`.
4. **Bounds & Null Validation**: For every slice with `len > 0`, the host verifies `ptr !== 0` and `(ptr >>> 0) + (len >>> 0) * stride <= memory.buffer.byteLength`, failing closed with `WEB_PAL_ERR_INVALID_ARG` (`-2`) or `WEB_PAL_ERR_OUT_OF_BOUNDS` (`-3`).
5. **Generation-Fenced Opaque Handles**: Surfaces use 64-bit `((generation << 32) | slot_id)` `i64` handles aligned with `x.infra.platform.surface_slot.SurfaceSlot`; async tickets (`transfer_ticket`, `image_ticket`, `font_ticket`, `frame_req_id`, `timer_id`) use 1-based `i32` IDs. `0` is always the invalid/null sentinel.
6. **Pre-Allocated Ingress Scratch Ring**: For incoming IME `compositionupdate`/`compositionend` UTF-8 strings, the JS host writes up to `16 KiB` directly into the fixed pre-allocated buffer returned by `kova_web_scratch_ptr()` / `kova_web_scratch_cap()` before calling `kova_web_on_ime`, avoiding dynamic heap allocation on every keystroke.

### 2.3 Canonical Error Codes & Capability Negotiation Bitmask

| Error Symbol | Code | Recoverable | Semantics |
| :--- | :---: | :---: | :--- |
| `WEB_PAL_OK` | `0` | Yes | Synchronous completion |
| `WEB_PAL_PENDING` | `-1` | Yes | Async ticket (`transfer`, `image`, `font`) still in flight |
| `WEB_PAL_ERR_INVALID_ARG` | `-2` | No | Null pointer with non-zero length, invalid UTF-8, or corrupt wire header |
| `WEB_PAL_ERR_OUT_OF_BOUNDS` | `-3` | No | `(ptr >>> 0) + byte_len > memory.buffer.byteLength` |
| `WEB_PAL_ERR_STALE_HANDLE` | `-4` | Yes | Unknown, destroyed, or stale-generation handle / `focus_generation` |
| `WEB_PAL_ERR_UNSUPPORTED` | `-5` | Yes | Requested capability or MIME format unavailable in active browser |
| `WEB_PAL_ERR_DEVICE_LOST` | `-6` | Yes | `GPUDevice.lost` / context reset; triggers `web_pal_surface_recover_device` + full-damage repaint |
| `WEB_PAL_ERR_PERMISSION_DENIED` | `-7` | Yes | Browser user-activation or permission gate rejected clipboard/transfer |
| `WEB_PAL_ERR_EXCEEDS_LIMIT` | `-8` | No | Exceeded `64 KiB`/`64 MiB` transfer cap, `65536` tape ops, or `256` `VirtualAX` nodes |
| `WEB_PAL_ERR_BUSY_HUMAN_IME` | `-9` | Yes | Synthetic/Agent action rejected during active human `ComposingPreedit` |

`web_pal_query_capabilities() -> i32` returns a 14-bit `CAP_*` bitmask (`0x0001` `CAP_WEBGPU_SDF_PRIMARY`, `0x0002` `CAP_OFFSCREEN_ZERO_COPY_ATLAS`, `0x0004` `CAP_CANVAS2D_FALLBACK`, `0x0008` `CAP_PARTIAL_DAMAGE_PRESENT`, `0x0010` `CAP_RING_SCROLL_MONO_GRID`, `0x0020` `CAP_FRACTIONAL_DPR`, `0x0040` `CAP_HOST_FONT_METRICS`, `0x0080` `CAP_PROGRESSIVE_FONT_STREAMING`, `0x0100` `CAP_HIDDEN_TEXTAREA_IME`, `0x0200` `CAP_ASYNC_CLIPBOARD_KVT1`, `0x0400` `CAP_DRAG_DROP_KVT1`, `0x0800` `CAP_IMAGE_BITMAP_CODEC`, `0x1000` `CAP_VIRTUAL_AX_OVERLAY`, `0x2000` `CAP_SHARED_WGSL_SURFACE`).

### 2.4 Host Import Families (`"kova:web_pal"`)

| Family | Import Name | Wasm Signature | Responsibility & Borrow Contract |
| :--- | :--- | :--- | :--- |
| **A. Surface & GPU/Canvas2D** | `web_pal_query_capabilities` | `() -> i32` | Query negotiated `CAP_*` host bitmask |
| | `web_pal_surface_create` | `(i32, f32, f32, f32, i32) -> i64` | Bind canvas slot to pre-warmed WebGPU SDF device or Canvas 2D fallback |
| | `web_pal_surface_resize` | `(i64, f32, f32, f32) -> i32` | DPR-aware backing resize clamped to `maxTextureDimension2D` |
| | `web_pal_surface_submit_tape` | `(i64, i64, i32, i32, i32, i32, i32, i32, i32, i32) -> i32` | Transient borrow of 31-op `RenderTape`, `PaintSlot` `f32[]`, `DamageRectPx[]`, and optional `ScrollBlitDesc` |
| | `web_pal_surface_present` | `(i64, i64) -> i32` | Submit GPU queue / swapchain frame; surface `-6` on `DeviceLost` |
| | `web_pal_surface_recover_device` | `(i64) -> i64` | Recreate GPU device/pipeline/atlases and bump surface generation |
| | `web_pal_surface_destroy` | `(i64) -> i32` | Unconfigure canvas, release GPU buffers/atlases, retire generation |
| | `web_pal_image_decode_async` | `(i32, i32, i32) -> i32` | Browser `createImageBitmap` async hardware decode (PNG/JPEG/WebP/AVIF) |
| | `web_pal_image_poll` | `(i32, i32, i32) -> i32` | Zero-copy upload to GPU texture; write `[w, h, tex_id]` to caller buffer |
| | `web_pal_image_destroy` | `(i32) -> i32` | Release `ImageBitmap` and GPU texture handle |
| **B. Clock & VSync** | `web_pal_monotonic_ns` | `() -> i64` | `Math.round(performance.now() * 1e6)` monotonic nanosecond clock |
| | `web_pal_request_animation_frame` | `(i64, i64) -> i32` | Coalesced VSync wakeup fenced by `Controller[T]` `target_epoch` |
| | `web_pal_cancel_animation_frame` | `(i32) -> i32` | Cancel pending `requestAnimationFrame` handle |
| | `web_pal_schedule_timeout_ms` | `(i64, i32) -> i32` | Non-blocking timer (`TimerHandle`) replacing blocking `sleep` |
| | `web_pal_cancel_timeout` | `(i32) -> i32` | Cancel pending host timer |
| **C. Input, IME & Transfer** | `web_pal_pointer_set_capture` | `(i64, i32, i32) -> i32` | DOM `setPointerCapture` / `releasePointerCapture` (`kova-ui-hybrid.mjs`) |
| | `web_pal_set_cursor_icon` | `(i64, i32) -> i32` | Update canvas CSS cursor from Pure-Kova hit-test outcome |
| | `web_pal_ime_sync_proxy` | `(i64, i64, i32, f32, f32, f32, f32, f32) -> i32` | Move/focus hidden `<textarea>` at `PureBoxAwareImeGeometry.ime_candidate_anchor` |
| | `web_pal_ime_clear_preedit` | `(i64, i64) -> i32` | Reset hidden `<textarea>` composition on blur / `focus_generation` bump |
| | `web_pal_transfer_write` | `(i32, i32, i32) -> i32` | Transient borrow of `KVT1` bytes -> async `ClipboardItem` write |
| | `web_pal_transfer_read` | `(i32, i32) -> i32` | Bounded (`64 KiB` default) async clipboard snapshot read -> `KVT1` ticket |
| | `web_pal_transfer_poll` | `(i32) -> i64` | Poll `KVT1` ticket (`-1` pending, `>= 0` byte len, `< -1` error) |
| | `web_pal_transfer_copy` | `(i32, i32, i32) -> i32` | Copy ready `KVT1` snapshot into caller-allocated Wasm buffer |
| | `web_pal_transfer_destroy` | `(i32) -> void` | Release host `transfer_ticket` memory |
| | `web_pal_drag_start` | `(i64, i32, i32, i32) -> i32` | Publish `KVT1` + `text/*` onto HTML5 `DataTransfer` drag session |
| **D. Font & Shaping Bridge** | `web_pal_font_query_grid_metrics` | `(i64, i32, i32, f32, f32, i32, i32, i32) -> i32` | Query `OffscreenCanvas` `FontGridMetrics` (`24 B`) for `FontInstance` |
| | `web_pal_font_measure_clusters` | `(i64, i32, i32, i32, i32, i32, i32) -> i32` | Batch-measure UAX #29 cluster advances in `0 KB` `HostSystemFont` mode |
| | `web_pal_font_shape_complex_span` | `(i64, i32, i32, i32, i32, i32) -> i32` | `KOV-1611` slow-path bridge strictly for `ComplexOrBidi` spans (`28 B` cells) |
| | `web_pal_font_raster_glyph_atlas` | `(i64, i64, i32, i32, f32, f32, i32, i32) -> i32` | `OffscreenCanvas` raster -> zero-copy `copyExternalImageToTexture` glyph atlas |
| | `web_pal_font_stream_subset` | `(i32, i32, i32, i32, i32) -> i32` | Async `FontFace` `.woff2` subset / progressive CJK shard stream |
| | `web_pal_font_stream_poll` | `(i32) -> i32` | Poll `FontFace` readiness to trigger `FontInstance.reconfigure` |
| **E. VirtualAX (`kova-ui-a11y`)** | `web_pal_vax_is_active` | `(i64) -> i32` | `1` when assistive tech/inspector active, `0` otherwise (`0` idle cost) |
| | `web_pal_vax_sync_tree` | `(i64, i64, i32, i32, i32) -> i32` | Sync `<= 256` keyed `VirtualAccessNode` items into ARIA shadow overlay |
| | `web_pal_vax_announce_live` | `(i64, i32, i32, i32) -> i32` | Emit `polite` / `assertive` `aria-live` announcement without focus steal |
| | `web_pal_vax_clear` | `(i64) -> i32` | Tear down surface ARIA shadow elements |

## 3. Graphics Pipeline: WebGPU SDF Primary + Zero-Copy Atlas + Canvas 2D Fallback

1. **Primary Fast Path (`95%` of UI primitives — Single `< 200`-LOC (`<= 199` LOC) WGSL SDF Uber-Shader)**:
   - Shares one `GPUDevice` with `web/runtime/kova-ui-shader.mjs`.
   - Pre-compiles one strictly `< 200`-line (`maximum: 199` LOC) WGSL Uber-Shader asynchronously via `device.createRenderPipelineAsync` **in parallel with `.wasm` network streaming**, hiding 50–150 ms of GPU driver shader compilation completely inside Wasm download time.
   - Renders `TAPE_FLAG_FAST_PRIMITIVE`, `TAPE_FLAG_FAST_RRECT4` (asymmetric `CornerRadii` + `StrokeAlign`), `TAPE_FLAG_FAST_SHADOW` (analytical Gaussian `BoxShadow`), linear/radial gradients, 3-band ring-scrolled `MonoGrid` textures, and `DrawParagraphSpan`/`DrawBitmap` textured quads in instanced draw calls with sRGB premultiplied alpha.
2. **Zero-Copy Auxiliary Atlas (`5%` arbitrary Bézier paths & glyph clusters)**:
   - Arbitrary `CubicTo` / `ArcTo` / `EvenOdd` vector paths (e.g., `TimelineLaneSurface` dependency curves, `SceneAnnotationOverlay` spotlight cutouts) and uncached glyph clusters rasterize onto an `OffscreenCanvas` 2D context and upload via `device.queue.copyExternalImageToTexture()` directly inside GPU VRAM—zero CPU `getImageData` readback and zero Wasm tessellation bloat.
3. **Automatic Canvas 2D Fallback**:
   - When `!navigator.gpu`, `requestAdapter() === null`, or `requestDevice()` fails (older Linux X11/Wayland iGPUs, software-only CI runners, restricted WebViews), `web_pal_surface_create` degrades transparently to a Canvas 2D dirty-rect `clip()` interpreter replaying the identical `RenderTape`.

## 4. Cross-Platform Consistency Matrix & Explicit Red Lines

| Subsystem | Execution Owner | Determinism Tier | Pure-Kova Wasm Authority (`x/**`) | Thin Browser Host Scope |
| :--- | :---: | :--- | :--- | :--- |
| **ReactiveGraph & `Controller[T]`** | `pure_kova_wasm` | `bit_exact_cross_platform` | `ReactiveGraph`, `AppScopes`, `SnapshotSignal`, `(UiKey, mount_generation)` & `Controller[T]` epoch fencing | `requestAnimationFrame` / `setTimeout` wakeups & monotonic ns clock |
| **Flex/Grid Layout** | `pure_kova_wasm` | `bit_exact_cross_platform` | `SceneCore` Flex/Grid solver, `PublicDockWorkspace`, `SumTree` / `VariableVirtualList`, 16×16 CSR `hit_test` | Root canvas `ResizeObserver`, `visualViewport` & `devicePixelRatio` |
| **UAX #9/#14/#29 & Text Layout** | `pure_kova_wasm` | `strut_locked_dual_tier` | UAX #9/#14/#29 tables, `KOV-1611` fast-path shaper, `ParaStrutMetrics`, `PureParagraphCache` (`2048 + 4`), `TextCoordTriple`, `PureBoxAwareImeGeometry` | Leaf `OffscreenCanvas` cluster advances (`0 KB` default), `KOV-1611` complex/BiDi slow hook, `FontFace` streaming |
| **DisplayList / RenderTape & Damage** | `pure_kova_wasm` | `bit_exact_cross_platform` | `x.ui.paint.Painter`, 31-opcode `RenderTape`, `VersionedPaintSlot` O(1) updates, single-pass Bézier-AABB damage | Stateless GPU/Canvas2D command replay within `DamageRectPx` |
| **ScrollDomain** | `pure_kova_wasm` | `bit_exact_cross_platform` | `IndependentScrollDomain` ring-blit planner, hazard detection, `PinItemOffset`, `ViewportSessionManager` | Non-passive `WheelEvent` forwarding & 3-band ring texture blit |
| **IME Composition** | `browser_host_pal` | `protocol_fenced_host_delegated` | `InputImeRouter` `focus_generation` fencing, post-commit dedup, `ActiveImePreemptBlocked` guard | Hidden `<textarea>` proxy positioned at `ime_candidate_anchor` for OS IME popup |
| **Clipboard/Transfer** | `browser_host_pal` | `protocol_fenced_host_delegated` | `AsyncClipboardService` (`64 KiB` cap, `StaleOwner` fence, `EmptySelectionCopyPolicy.NoOp`) | `navigator.clipboard`, `ClipboardItem` & `DataTransfer` `KVT1` broker |
| **Accessibility / VirtualAX** | `browser_host_pal` | `viewport_bounded_host_delegated` | `AccessibilityState.project_on_demand` (`<= 256` nodes, `0` cost when inactive), 64-bit VirtualAX IDs | `kova-ui-a11y.mjs` `pointer-events:none` ARIA shadow overlay & `kova-ui-agent.mjs` |
| **GPU / Raster Backend** | `browser_host_pal` | `perceptual_ssim_locked` | `SurfaceSlot` backing extent rounding, `DeviceLost` generation recovery, premultiplied sRGB contract | `< 200`-LOC (`<= 199` LOC) WebGPU SDF Uber-Shader, `copyExternalImageToTexture` atlas, `createImageBitmap`, Canvas 2D fallback |

### Seven Hard Architectural Red Lines

1. **No DOM-Measured Text Layout Feedback Loop**: Measuring text via offscreen `<span>`/`<div>` DOM reflow (`getBoundingClientRect` / `offsetWidth`) is strictly forbidden.
2. **No Browser CSS Flexbox/Grid Inside Self-Drawn Surfaces**: CSS layout never participates in self-drawn `NodeBounds`; desktop `kova_ui_sim` and all three browser engines (Blink, WebKit, Gecko) produce bit-identical layout rectangles.
3. **No JS Virtual-DOM Diffing**: Self-drawn views emit binary `RenderTape` + `PaintSlot` mutations directly; no JS VDOM tree or framework reconciler sits between Kova and WebGPU/Canvas2D.
4. **No Chrome `Runtime.evaluate`**: Inspection, testing, clipboard, and Agent automation route exclusively through authenticated `VirtualAX` / `kova-ui-agent.mjs` (`WebMCP`) contracts, never raw JS eval injection.
5. **Zero Heavy Native C/C++ Libraries Inside `.wasm`**: Compiling Skia, HarfBuzz, FreeType, ICU4C, `libpng`, `libwebp`, or `libjpeg` into Wasm is forbidden.
6. **Human IME Sovereignty**: Synthetic Agent actions (`SyntheticAgentCdp` / `kova-ui-agent`) MUST fail closed with `WEB_PAL_ERR_BUSY_HUMAN_IME` (`human_editing`) whenever `InputImeRouter` is in `ComposingPreedit`.
7. **Zero Idle VirtualAX Tax**: When `web_pal_vax_is_active == 0`, Pure-Kova performs zero `VirtualAX` projections and the browser host mounts zero hidden ARIA DOM nodes.

## 5. `<= 550 KiB / < 5000 ms` First-Paint Budget & Progressive Font Strategy

### 5.1 Hard Compressed Byte Budget Ledger (`<= 563,200 B` / `550 KiB`)

| Component ID | Hard Cap (Compressed) | Default `HostSystemFont` Mode | Role & Enforcement Notes |
| :--- | ---: | ---: | :--- |
| `pure_kova_core_and_ui_wasm` | `460,800 B` (`<= 450 KiB`) | `460,800 B` (`450 KiB`) | Freestanding `wasm32` 3-spine core + `x.ui.surfaces` + UAX tables (`--gc-sections`, LTO, DWARF sidecar stripped, `wasm-opt -Oz`, `.wasm.br` q11) |
| `html_boot_shell_and_wgsl_uber_shader` | `8,192 B` (`<= 8 KiB`) | `8,192 B` (`8 KiB`) | Instant-paint inline HTML/CSS skeleton, `<link rel="preload" as="fetch" type="application/wasm" crossorigin>`, and `< 200`-LOC (`<= 199` LOC) WGSL SDF Uber-Shader |
| `web_pal_js_host_loader` | `27,648 B` (`<= 27 KiB`) | `27,648 B` (`27 KiB`) | Thin `kova:web_pal` ESM loader + `@kova-pl/ui-web-runtime` modules + `KVT1` `web_transfer.mjs` (`8 + 27 = 35 KiB` / `35,840 B` hard ceiling for combined HTML+JS+WGSL glue; measured baseline: `14,826 B` shipped `web/runtime/*.mjs`, `18,831 B` with `web_transfer.mjs`) |
| `initial_latin_subset_font_and_metrics` | `32,767 B` (`< 32 KiB`) | `0 B` (`0 KiB`) | Strictly `== 0 B` in default `HostSystemFont` mode; reserves strictly `< 32 KiB` (`<= 32,767 B`) within the `550 KiB` envelope when opt-in `DeterministicSubsetFont` (`mono-ascii-subset.woff2`) is enabled |
| `headroom` | `33,793 B` (`~33.0 KiB`) | `0 B` (`0 KiB`) | Unallocated safety reserve balancing the `32,767 B` (`< 32 KiB`) subset font reserve so all component caps sum exactly to `563,200 B` (`550 KiB`) without allowing Wasm (`<= 450 KiB`) or glue (`<= 35 KiB`) to raid headroom |
| **Total Envelope** | **`563,200 B` (`550 KiB`)** | **`496,640 B` (`485 KiB`)** | Enforced independently per sub-budget by `scripts/check_web_pal_contract.py --strict` and `tests/wasm/test_web_pal_contract.mjs` |

### 5.2 Three-Way Parallel Boot & Cold First-Frame Latency Ledger (`< 5000 ms`)

At `T + 0 ms`, the `<= 8 KiB` inline skeleton HTML paints immediately and launches three concurrent pipelines: (1) `WebAssembly.instantiateStreaming(fetch(wasmUrl), webPalImports)`, (2) `navigator.gpu.requestAdapter() -> requestDevice() -> createRenderPipelineAsync(wgslUberShader)`, and (3) initial application data `fetch`. Because WGSL driver compilation (`50–150 ms`) and streaming Wasm baseline compilation overlap with network transfer, only the post-download tail contributes to critical-path TTI:

| Critical-Path Phase | Slow 4G Cold CI Gate (`1.6 Mbps`, `150 ms` RTT, `4x` CPU) | Broadband / Fast 4G Target (`>= 10 Mbps`, `40 ms` RTT) |
| :--- | ---: | ---: |
| `fetch` | `3,400 ms` | `950 ms` |
| `wasm_compile_instantiate` (post-stream tail + pipeline join) | `650 ms` | `280 ms` |
| `font_bootstrap` (`OffscreenCanvas` grid probe + `ParaStrutMetrics`) | `250 ms` | `80 ms` |
| `first_layout_and_tape` (`SceneCore` + `PureParagraph` + `RenderTape`) | `220 ms` | `90 ms` |
| `first_gpu_present` (glyph atlas zero-copy upload + `queue.submit`) | `180 ms` | `60 ms` |
| **Total Cold First-Frame (`TTI`)** | **`4,700 ms` (`< 5,000 ms` / `<= 4,999 ms` hard cap)** | **`1,460 ms` (`<= 1,800 ms` hard cap)** |

Repeat visits hit `Cache-Control: public, max-age=31536000, immutable`, browser Wasm machine-code cache, and WebGPU pipeline cache for **`<= 300 ms`** cold-tab first frame.

### 5.3 Dual-Mode Typography & Progressive CJK/Emoji Chunking Strategy

1. **Default Mode — `HostSystemFont` (`0 B` First-Paint Font Download)**:
   - Uses OS-installed system fonts (`PingFang SC`, `Hiragino Sans`, `Microsoft YaHei`, `Noto Sans CJK`, native color Emoji) measured and rasterized via `OffscreenCanvas` -> `copyExternalImageToTexture`.
   - Pure-Kova `ParaStrutMetrics` enforces a cross-OS minimum ascent/descent floor so line heights and scroll heights remain deterministic without downloading multi-megabyte font files.
2. **Opt-In Pixel-Parity Mode — `DeterministicSubsetFont` (`< 32 KiB` / `<= 32,767 B` Lazy Subpath)**:
   - Published at `@kova-pl/ui-web-runtime/fonts/mono-ascii-subset.woff2` (OFL/Apache-2.0 ASCII `U+0020–007E` + Box Drawing `U+2500–257F`, strictly `< 32,768 B`, excluded from the default bundle).
   - Never blocks first paint: frame 1 renders with `HostSystemFont`; when `web_pal_font_stream_poll` returns `0`, Pure-Kova calls instance-scoped `FontInstance.reconfigure` (`KOV-1579`) to re-measure and refresh only subscribed surfaces.
3. **Progressive `unicode-range` CJK/Emoji Shards (`<= 96 KiB` per chunk, Monolithic Bundles Forbidden)**:
   - Applications opting into custom web CJK/Emoji typography MUST partition glyphs into non-blocking frequency shards (`tag_id = 0` ASCII/Box `< 32 KiB` / `<= 32,767 B`, `tag_id = 1` Latin-Ext `<= 28 KiB`, `tag_id = 2` CJK Punctuation + Top-500 Hanzi `<= 64 KiB`, `tag_id = 3+` Level-1 Hanzi/Hangul/Kana shards `<= 96 KiB` each) streamed on demand via `web_pal_font_stream_subset` while uncached scalars render immediately through `HostSystemFont` fallback.

## 6. Rejected Alternatives & CI Gate Enforcement Plan

- **Rejected — Bundling Skia/CanvasKit + HarfBuzz + CJK `.woff2` in Wasm**: blows compressed first-paint payload to `8–20 MB` (`20–90 s` on Slow 4G), violating `< 5 s` cold start.
- **Rejected — Lowering Self-Drawn Surfaces (`MonoCodeSurface`, `DiffSurface`, `AgentTimeline`) to HTML/CSS Flexbox**: reintroduces browser layout reflow jitter at 10k+ streaming rows and breaks bit-exact geometry/hit-test parity with native desktop hosts (lightweight SSR/DOM views remain served by `kova-ui-resume.mjs`).
- **Rejected — Full-Frame Wasm CPU Software RGBA Rasterization**: `4K@2x` (`33 MB`/frame) CPU-to-GPU upload saturates memory bandwidth and misses 120Hz frame budgets.

### CI Enforcement Roadmap (`W0` -> `W4`)

- **W0-1 (`KOV-1612`, active now)**: `python3 scripts/check_web_pal_contract.py --strict` and `node tests/wasm/test_web_pal_contract.mjs` validate `contracts/web-drawn/web-pal-v1.json` against `contracts/web-drawn/web-pal-v1.schema.json` **and** against an independent frozen v1 pin table (all 35 `"kova:web_pal"` import signatures, 12 `wasm_exports`, 10 `WEB_PAL_*` error codes, 14 `CAP_*` capability bits, 9 consistency-matrix owners/boundaries, per-component `<= 450 KiB` Wasm / `<= 35 KiB` glue / `== 0 B` default font / `< 32 KiB` subset font / `< 200` LOC WGSL / `<= 1,800 ms` broadband / `< 5,000 ms` Slow 4G caps, and live `web/runtime/*.mjs` + `web_transfer.mjs` gzip sizes).
- **W0-2 (`KOV-1613`)**: `wasm-objdump` zero-`env.*`/`wasi_*` import gate + 16× `memory.grow` stress test (`test_wasm_web_pal_mem.mjs`).
- **W3-1 (`KOV-1618`)**: `kova ui build --target=web-drawn` production artifact size gate (`check_web_drawn_budget.py`) enforcing `.wasm.br <= 450 KiB`, total compressed bundle `<= 550 KiB`, and `0` default font requests.
- **W4-1 (`KOV-1619`)**: Chromium / WebKit / Firefox × native `kova_ui_sim` golden SSIM (`>= 0.99`) differential TCK and throttled Slow 4G `< 5,000 ms` first-frame telemetry gate.

## 7. W4-1 Cross-Browser Support Matrix, Reference Workbench, Telemetry & Tuning Guide (`KOV-1619`)

### 7.1 Zero-Fork Reference Workbench (`examples/web_drawn_workbench/`)

`examples/web_drawn_workbench/main.kova` compiles the identical Pure-Kova business UI logic validated by `examples/desktop_sdk/main.kova` and `examples/agent_workbench/main.kova` strictly against public `desktop-sdk-v1` packages (`PublicDockWorkspace`, 10,000-row keyed `VirtualWorkbenchList`, `BoundedSurfacePresenter`, `FontInstance` 14pt/16pt switching, `DiffSurface` copy extraction, `AsyncClipboardService` `KVT1`, and `<= 256` `VirtualAX` projection).

- **Build & Budget Gate**: `python3 examples/web_drawn_workbench/build.py --out-dir kova-out/web-drawn-workbench`
- **Cross-Platform Parity TCK**: `node --test tests/wasm/test_cross_platform_parity_tck.mjs` (set `KOVA_WEB_PLAYWRIGHT=1` for live Chromium/WebKit/Firefox E2E; set `KOVA_TCK_REPORT_PATH` to export JSON evidence)
- **Slow 4G `<= 5.0 s` Cold-Load Gate**: `node --test tests/wasm/test_cold_load_5s_gate.mjs` (set `KOVA_WEB_PLAYWRIGHT=1` for live Playwright+CDP throttling; set `KOVA_PERF_REPORT_PATH` to export waterfall JSON)

### 7.2 Cross-Browser × Native `kova_ui_sim` Support & Parity Matrix

Verified at canonical `1006 x 640 @ 2x` viewport in `DeterministicSubsetFont` mode across 5 interactive phases (initial 10k mount, sash drag `0.35 -> 0.42`, 10k scroll to row `5000`, Chinese IME `"审计"` / Emoji `"🚀"` filter + `14pt -> 16pt` font switch, and Diff hunk approval + `KVT1` clipboard):

| Target | Engine | Primary / Fallback Backend | `NodeBounds` Parity | `VirtualAX` (`<= 256`) Parity | Hit-Test Parity | Golden SSIM (`>= 0.99`) | Page Errors |
| :--- | :--- | :--- | :---: | :---: | :---: | :---: | :---: |
| **Native `kova_ui_sim`** | Pure-Kova | Headless Reference Oracle | Baseline (`39/39`) | Baseline (`38/38`) | Baseline (`12/12`) | `1.000000` | `0` |
| **Chromium** | Blink | WebGPU SDF (`< 200` LOC WGSL) / Canvas 2D | `100%` (`39/39`) | `100%` (`38/38`) | `100%` (`12/12`) | `0.9994` (`0.999399–0.999475`) | `0` |
| **WebKit / Safari** | WebKit | WebGPU SDF / Canvas 2D | `100%` (`39/39`) | `100%` (`38/38`) | `100%` (`12/12`) | `0.9994` (`0.999395–0.999472`) | `0` |
| **Firefox** | Gecko | Canvas 2D / WebGPU | `100%` (`39/39`) | `100%` (`38/38`) | `100%` (`12/12`) | `0.9978` (`0.997616–0.997918`) | `0` |

### 7.3 Measured Cold-Load & Warm-Load Telemetry (`20` Samples / Profile)

Measured with `tests/wasm/test_cold_load_5s_gate.mjs` over the packed `examples/web_drawn_workbench` bundle (`29,248 B` `.br` live packed, `0` default font requests) and modeled at the full `485 KiB` (`496,640 B`) default `HostSystemFont` worst-case Wasm+Glue ceiling, gated on skeleton removal, non-empty self-drawn pixels, and first click interaction acknowledgement:

| Profile | Network / Cache Envelope | `p50` (ms) | `p95` (ms) | `max` (ms) | CI Gate Cap | Status |
| :--- | :--- | ---: | ---: | ---: | ---: | :---: |
| **Broadband / Fast 4G (Cold)** | `10 Mbps` / `40 ms` RTT / `1x` CPU | `649.67` | `658.51` | `658.62` | `<= 1,800 ms` | PASS |
| **Slow 4G (Cold)** | `1.6 Mbps` / `150 ms` RTT / `4x` CPU | `3,400.86` | `3,408.70` | `3,421.89` | `< 5,000 ms` | PASS |
| **Warm Repeat Visit** | `Cache-Control: immutable` + Wasm cache | `131.29` | `141.02` | `141.57` | `<= 300 ms` | PASS |

### 7.4 Production Tuning Guide

1. **Keep Default First-Paint Font Requests Strictly Zero**: Stay in `HostSystemFont` mode for frame 1 (`0 B` font transfer); load `@kova-pl/ui-web-runtime/fonts/mono-ascii-subset.woff2` (`< 32 KiB`) or progressive `unicode-range` CJK shards (`<= 96 KiB`) asynchronously after first paint via `web_pal_font_stream_subset`.
2. **Preserve Streaming Compilation & Immutable Caching**: Serve `app.<hash>.wasm` with `Content-Type: application/wasm`, `Content-Encoding: br` (or `gzip`), and `Cache-Control: public, max-age=31536000, immutable` from `cdn-headers.json` so `WebAssembly.instantiateStreaming` overlaps download with baseline compilation and repeat tabs land in `<= 300 ms`.
3. **Avoid CPU Readbacks & Lazy-Load Optional Modules**: Keep `kova-ui-a11y.mjs`, `kova-ui-agent.mjs`, `kova-ui-shader.mjs`, and `web_transfer.mjs` deferred via `createLazyExtensionLoader`, never call `getImageData` inside frame loops, and route custom vectors through `OffscreenCanvas -> copyExternalImageToTexture`.

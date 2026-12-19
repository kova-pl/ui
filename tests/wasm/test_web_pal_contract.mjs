import assert from "node:assert/strict"
import {createHash} from "node:crypto"
import {execFileSync} from "node:child_process"
import {existsSync, readFileSync} from "node:fs"
import {join} from "node:path"
import test from "node:test"
import {fileURLToPath} from "node:url"
import {gzipSync} from "node:zlib"

const rootDir = fileURLToPath(new URL("../..", import.meta.url))
const schemaPath = join(rootDir, "contracts/web-drawn/web-pal-v1.schema.json")
const contractPath = join(rootDir, "contracts/web-drawn/web-pal-v1.json")
const docPath = join(rootDir, "docs/web-self-drawn.md")

const schema = JSON.parse(readFileSync(schemaPath, "utf8"))
const contract = JSON.parse(readFileSync(contractPath, "utf8"))

const DEPRECATED_PATHS = [
  "contracts/web-pal-v1.json",
  "contracts/web-pal-v1.schema.json",
  "docs/adr-0001-kov-1612-web-pal-self-drawn-w0.md",
]

// ---------------------------------------------------------------------------
// Independent Frozen Expected v1 Pin Tables (NEVER derived from contract JSON)
// ---------------------------------------------------------------------------

const FROZEN_HOST_HEADER_SHA256 = "ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702"
const MAX_TOTAL_BYTES = 550 * 1024                // <= 563,200 B
const MAX_WASM_BYTES = 450 * 1024                 // <= 460,800 B
const MAX_GLUE_COMBINED_BYTES = 35 * 1024         // <= 35,840 B
const MAX_HTML_WGSL_BYTES = 8 * 1024              // <= 8,192 B
const MAX_JS_LOADER_BYTES = 27 * 1024             // <= 27,648 B
const EXCLUSIVE_MAX_SUBSET_FONT_BYTES = 32 * 1024 // < 32,768 B (max 32,767 B)
const EXCLUSIVE_MAX_WGSL_LINES = 200              // < 200 LOC (max 199 LOC)
const EXCLUSIVE_MAX_SLOW_4G_MS = 5000             // < 5,000 ms (max 4,999 ms)
const MAX_BROADBAND_MS = 1800                     // <= 1,800 ms

const REQUIRED_PHASES = Object.freeze([
  "fetch",
  "wasm_compile_instantiate",
  "font_bootstrap",
  "first_layout_and_tape",
  "first_gpu_present",
])

const FROZEN_V1_ERROR_CODES = Object.freeze({
  WEB_PAL_OK: 0,
  WEB_PAL_PENDING: -1,
  WEB_PAL_ERR_INVALID_ARG: -2,
  WEB_PAL_ERR_OUT_OF_BOUNDS: -3,
  WEB_PAL_ERR_STALE_HANDLE: -4,
  WEB_PAL_ERR_UNSUPPORTED: -5,
  WEB_PAL_ERR_DEVICE_LOST: -6,
  WEB_PAL_ERR_PERMISSION_DENIED: -7,
  WEB_PAL_ERR_EXCEEDS_LIMIT: -8,
  WEB_PAL_ERR_BUSY_HUMAN_IME: -9,
})

const FROZEN_V1_CAPABILITIES = Object.freeze({
  CAP_WEBGPU_SDF_PRIMARY: [0, 0x0001, false],
  CAP_OFFSCREEN_ZERO_COPY_ATLAS: [1, 0x0002, false],
  CAP_CANVAS2D_FALLBACK: [2, 0x0004, true],
  CAP_PARTIAL_DAMAGE_PRESENT: [3, 0x0008, true],
  CAP_RING_SCROLL_MONO_GRID: [4, 0x0010, false],
  CAP_FRACTIONAL_DPR: [5, 0x0020, true],
  CAP_HOST_FONT_METRICS: [6, 0x0040, true],
  CAP_PROGRESSIVE_FONT_STREAMING: [7, 0x0080, true],
  CAP_HIDDEN_TEXTAREA_IME: [8, 0x0100, true],
  CAP_ASYNC_CLIPBOARD_KVT1: [9, 0x0200, false],
  CAP_DRAG_DROP_KVT1: [10, 0x0400, true],
  CAP_IMAGE_BITMAP_CODEC: [11, 0x0800, true],
  CAP_VIRTUAL_AX_OVERLAY: [12, 0x1000, true],
  CAP_SHARED_WGSL_SURFACE: [13, 0x2000, false],
})

const FROZEN_V1_IMPORTS = Object.freeze({
  // surface (10)
  web_pal_query_capabilities: {family: "surface", params: [], results: ["i32"]},
  web_pal_surface_create: {family: "surface", params: ["i32", "f32", "f32", "f32", "i32"], results: ["i64"]},
  web_pal_surface_resize: {family: "surface", params: ["i64", "f32", "f32", "f32"], results: ["i32"]},
  web_pal_surface_submit_tape: {
    family: "surface",
    params: ["i64", "i64", "i32", "i32", "i32", "i32", "i32", "i32", "i32", "i32"],
    results: ["i32"],
  },
  web_pal_surface_present: {family: "surface", params: ["i64", "i64"], results: ["i32"]},
  web_pal_surface_recover_device: {family: "surface", params: ["i64"], results: ["i64"]},
  web_pal_surface_destroy: {family: "surface", params: ["i64"], results: ["i32"]},
  web_pal_image_decode_async: {family: "surface", params: ["i32", "i32", "i32"], results: ["i32"]},
  web_pal_image_poll: {family: "surface", params: ["i32", "i32", "i32"], results: ["i32"]},
  web_pal_image_destroy: {family: "surface", params: ["i32"], results: ["i32"]},
  // clock_vsync (5)
  web_pal_monotonic_ns: {family: "clock_vsync", params: [], results: ["i64"]},
  web_pal_request_animation_frame: {family: "clock_vsync", params: ["i64", "i64"], results: ["i32"]},
  web_pal_cancel_animation_frame: {family: "clock_vsync", params: ["i32"], results: ["i32"]},
  web_pal_schedule_timeout_ms: {family: "clock_vsync", params: ["i64", "i32"], results: ["i32"]},
  web_pal_cancel_timeout: {family: "clock_vsync", params: ["i32"], results: ["i32"]},
  // input_ime_transfer (10)
  web_pal_pointer_set_capture: {family: "input_ime_transfer", params: ["i64", "i32", "i32"], results: ["i32"]},
  web_pal_set_cursor_icon: {family: "input_ime_transfer", params: ["i64", "i32"], results: ["i32"]},
  web_pal_ime_sync_proxy: {
    family: "input_ime_transfer",
    params: ["i64", "i64", "i32", "f32", "f32", "f32", "f32", "f32"],
    results: ["i32"],
  },
  web_pal_ime_clear_preedit: {family: "input_ime_transfer", params: ["i64", "i64"], results: ["i32"]},
  web_pal_transfer_write: {family: "input_ime_transfer", params: ["i32", "i32", "i32"], results: ["i32"]},
  web_pal_transfer_read: {family: "input_ime_transfer", params: ["i32", "i32"], results: ["i32"]},
  web_pal_transfer_poll: {family: "input_ime_transfer", params: ["i32"], results: ["i64"]},
  web_pal_transfer_copy: {family: "input_ime_transfer", params: ["i32", "i32", "i32"], results: ["i32"]},
  web_pal_transfer_destroy: {family: "input_ime_transfer", params: ["i32"], results: []},
  web_pal_drag_start: {family: "input_ime_transfer", params: ["i64", "i32", "i32", "i32"], results: ["i32"]},
  // font_text (6)
  web_pal_font_query_grid_metrics: {
    family: "font_text",
    params: ["i64", "i32", "i32", "f32", "f32", "i32", "i32", "i32"],
    results: ["i32"],
  },
  web_pal_font_measure_clusters: {
    family: "font_text",
    params: ["i64", "i32", "i32", "i32", "i32", "i32", "i32"],
    results: ["i32"],
  },
  web_pal_font_shape_complex_span: {
    family: "font_text",
    params: ["i64", "i32", "i32", "i32", "i32", "i32"],
    results: ["i32"],
  },
  web_pal_font_raster_glyph_atlas: {
    family: "font_text",
    params: ["i64", "i64", "i32", "i32", "f32", "f32", "i32", "i32"],
    results: ["i32"],
  },
  web_pal_font_stream_subset: {
    family: "font_text",
    params: ["i32", "i32", "i32", "i32", "i32"],
    results: ["i32"],
  },
  web_pal_font_stream_poll: {family: "font_text", params: ["i32"], results: ["i32"]},
  // virtual_ax (4)
  web_pal_vax_is_active: {family: "virtual_ax", params: ["i64"], results: ["i32"]},
  web_pal_vax_sync_tree: {family: "virtual_ax", params: ["i64", "i64", "i32", "i32", "i32"], results: ["i32"]},
  web_pal_vax_announce_live: {family: "virtual_ax", params: ["i64", "i32", "i32", "i32"], results: ["i32"]},
  web_pal_vax_clear: {family: "virtual_ax", params: ["i64"], results: ["i32"]},
})

const FROZEN_V1_EXPORTS = Object.freeze({
  memory: {kind: "memory", params: [], results: []},
  kova_web_abi_version: {kind: "function", params: [], results: ["i32"]},
  kova_web_scratch_ptr: {kind: "function", params: [], results: ["i32"]},
  kova_web_scratch_cap: {kind: "function", params: [], results: ["i32"]},
  kova_web_app_init: {kind: "function", params: ["i32", "f32", "f32", "f32", "i32"], results: ["i64"]},
  kova_web_on_vsync: {kind: "function", params: ["i64", "i64", "i64"], results: ["i32"]},
  kova_web_on_resize: {kind: "function", params: ["i64", "f32", "f32", "f32"], results: ["i32"]},
  kova_web_on_pointer: {
    kind: "function",
    params: ["i64", "i64", "i32", "i32", "i32", "f32", "f32", "i32"],
    results: ["i32"],
  },
  kova_web_on_wheel: {
    kind: "function",
    params: ["i64", "i64", "f32", "f32", "f32", "f32", "i32", "i32"],
    results: ["i32"],
  },
  kova_web_on_key: {
    kind: "function",
    params: ["i64", "i64", "i64", "i32", "i32", "i32", "i32"],
    results: ["i32"],
  },
  kova_web_on_ime: {kind: "function", params: ["i64", "i64", "i64", "i32", "i32"], results: ["i32"]},
  kova_web_on_focus_lost: {kind: "function", params: ["i64", "i64"], results: ["i32"]},
})

const FROZEN_V1_CONSISTENCY_MATRIX = Object.freeze({
  reactive_graph_and_controller: {
    name: "ReactiveGraph & Controller[T]",
    owner: "pure_kova_wasm",
    tier: "bit_exact_cross_platform",
    modules: ["x/app/scope.kova", "x/ui/store/snapshot_signal.kova", "x/ui/drawn_component.kova"],
    kovaTokens: ["Controller[T]", "AppScopes", "Pure-Kova Wasm"],
    hostTokens: ["requestAnimationFrame", "zero reactive graph state"],
  },
  flex_grid_layout: {
    name: "Flex/Grid Layout",
    owner: "pure_kova_wasm",
    tier: "bit_exact_cross_platform",
    modules: [
      "x/infra/compositor/scene_core.kova",
      "x/ui/surfaces/sum_tree.kova",
      "x/ui/surfaces/variable_list.kova",
      "x/ui/workbench/dock_model.kova",
    ],
    kovaTokens: ["SceneCore", "SumTree", "16x16 CSR"],
    hostTokens: ["ResizeObserver", "devicePixelRatio"],
  },
  uax_and_text_layout: {
    name: "UAX #9/#14/#29 & Text Layout",
    owner: "pure_kova_wasm",
    tier: "strut_locked_dual_tier",
    modules: [
      "x/ui/text_shaper.kova",
      "x/ui/paragraph_shaper.kova",
      "x/ui/text_mapping.kova",
      "x/infra/text/unicode_grapheme.kova",
      "x/infra/text/unicode_linebreak.kova",
      "x/infra/text/unicode_bidi.kova",
    ],
    kovaTokens: ["ParaStrutMetrics", "PureParagraphCache", "PureBoxAwareImeGeometry"],
    hostTokens: ["OffscreenCanvas", "FontFace"],
  },
  display_list_rendertape_and_damage: {
    name: "DisplayList / RenderTape & Damage",
    owner: "pure_kova_wasm",
    tier: "bit_exact_cross_platform",
    modules: [
      "x/infra/render/tape.kova",
      "x/infra/render/display_list.kova",
      "x/infra/render/damage.kova",
      "x/ui/paint.kova",
      "x/ui/retained_recording.kova",
    ],
    kovaTokens: ["31-opcode", "RenderTape", "VersionedPaintSlot"],
    hostTokens: ["Stateless frame consumer", "DamageRectPx"],
  },
  scroll_domain: {
    name: "ScrollDomain",
    owner: "pure_kova_wasm",
    tier: "bit_exact_cross_platform",
    modules: [
      "x/ui/scroll_domain.kova",
      "x/ui/surfaces/viewport_session.kova",
      "x/infra/render/mono_grid_pal.kova",
    ],
    kovaTokens: ["IndependentScrollDomain", "ViewportSessionManager", "HOLD_IME_COMPOSITION"],
    hostTokens: ["WheelEvent", "ScrollBlitDesc"],
  },
  ime_composition: {
    name: "IME Composition",
    owner: "browser_host_pal",
    tier: "protocol_fenced_host_delegated",
    modules: [
      "x/infra/platform/input_ime_router.kova",
      "x/ui/paragraph_shaper.kova",
      "x/ui/text_mapping.kova",
    ],
    kovaTokens: ["InputImeRouter", "focus_generation", "ActiveImePreemptBlocked"],
    hostTokens: ["hidden <textarea>", "ime_candidate_anchor"],
  },
  clipboard_transfer: {
    name: "Clipboard/Transfer",
    owner: "browser_host_pal",
    tier: "protocol_fenced_host_delegated",
    modules: ["web/runtime/web_transfer.mjs"],
    kovaTokens: ["AsyncClipboardService", "64 KiB", "EmptySelectionCopyPolicy.NoOp"],
    hostTokens: ["navigator.clipboard", "KVT1"],
  },
  accessibility_virtual_ax: {
    name: "Accessibility / VirtualAX",
    owner: "browser_host_pal",
    tier: "viewport_bounded_host_delegated",
    modules: [
      "x/ui/cdp_dom_ax.kova",
      "web/runtime/kova-ui-a11y.mjs",
      "web/runtime/kova-ui-agent.mjs",
    ],
    kovaTokens: ["AccessibilityState.project_on_demand", "VirtualAxSubtree", "<= 256"],
    hostTokens: ["kova-ui-a11y.mjs", "pointer-events:none", "kova-ui-agent.mjs"],
  },
  gpu_raster_backend: {
    name: "GPU / Raster Backend",
    owner: "browser_host_pal",
    tier: "perceptual_ssim_locked",
    modules: ["x/infra/platform/surface_slot.kova", "web/runtime/kova-ui-shader.mjs"],
    kovaTokens: ["SurfaceSlot", "BoundedSurfacePresenter", "DeviceLost"],
    hostTokens: ["WGSL SDF", "copyExternalImageToTexture", "Canvas2D fallback"],
  },
})

const WASM_TYPE_OPCODES = new Map([
  ["i32", 0x7f],
  ["i64", 0x7e],
  ["f32", 0x7d],
  ["f64", 0x7c],
])

function assertContractMatchesFrozenV1(candidate) {
  assert.equal(candidate.id, "kova.ui.web_pal.v1")
  assert.equal(candidate.import_namespace, "kova:web_pal")
  assert.equal(candidate.abi_version, 1)
  assert.equal(candidate.wasm_target, "wasm32-unknown-unknown")
  assert.equal(candidate.frozen_c_host_abi?.sha256, FROZEN_HOST_HEADER_SHA256)
  assert.equal(candidate.frozen_c_host_abi?.modified, false)

  // Strict < 200 LOC WGSL check
  const wgslLines = candidate.graphics_pipeline?.wgsl_uber_shader_max_lines
  assert.ok(
    Number.isInteger(wgslLines) && wgslLines > 0 && wgslLines < EXCLUSIVE_MAX_WGSL_LINES,
    `wgsl_uber_shader_max_lines (${wgslLines}) must be strictly < ${EXCLUSIVE_MAX_WGSL_LINES}`,
  )

  // Strict < 32 KiB subset font & == 0 B default font checks
  const pfs = candidate.progressive_font_strategy
  assert.equal(pfs?.default_first_paint_font_bytes, 0)
  assert.ok(
    Number.isInteger(pfs?.deterministic_subset_max_bytes) &&
      pfs.deterministic_subset_max_bytes > 0 &&
      pfs.deterministic_subset_max_bytes < EXCLUSIVE_MAX_SUBSET_FONT_BYTES,
    `deterministic_subset_max_bytes (${pfs?.deterministic_subset_max_bytes}) must be < ${EXCLUSIVE_MAX_SUBSET_FONT_BYTES}`,
  )
  const tag0 = pfs?.progressive_shards?.find(s => s.tag_id === 0)
  assert.ok(tag0, "missing tag_id=0 progressive font shard")
  assert.equal(tag0.max_compressed_bytes, pfs.deterministic_subset_max_bytes)
  assert.ok(tag0.max_compressed_bytes < EXCLUSIVE_MAX_SUBSET_FONT_BYTES)

  // Exact error codes pin check
  const actualErrors = Object.fromEntries(candidate.error_codes.map(e => [e.name, e.code]))
  assert.equal(candidate.error_codes.length, Object.keys(FROZEN_V1_ERROR_CODES).length)
  assert.deepEqual(actualErrors, FROZEN_V1_ERROR_CODES)

  // Exact capability bitmask pin check
  const actualCaps = Object.fromEntries(
    candidate.capabilities_bitmask.map(c => {
      assert.equal(parseInt(c.mask_hex, 16), c.mask_u32)
      assert.equal((1 << c.bit) >>> 0, c.mask_u32 >>> 0)
      return [c.name, [c.bit, c.mask_u32, c.required_baseline]]
    }),
  )
  assert.equal(candidate.capabilities_bitmask.length, Object.keys(FROZEN_V1_CAPABILITIES).length)
  assert.deepEqual(actualCaps, FROZEN_V1_CAPABILITIES)

  // Exact 35 kova:web_pal imports pin check
  const seenImports = new Map()
  for (const fam of candidate.import_families) {
    for (const imp of fam.imports) {
      assert.equal(imp.module, "kova:web_pal")
      assert.equal(imp.blocking, false)
      assert.equal(imp.reentrant_into_wasm, false)
      assert.equal(seenImports.has(imp.name), false, `duplicate import ${imp.name}`)
      seenImports.set(imp.name, {
        family: fam.family_id,
        params: imp.params.map(p => p.wasm_type),
        results: [...imp.results],
      })
    }
  }
  assert.deepEqual(
    [...seenImports.keys()].sort(),
    Object.keys(FROZEN_V1_IMPORTS).sort(),
    "kova:web_pal import symbol set drifted from frozen v1 pin table",
  )
  for (const [name, expectedSig] of Object.entries(FROZEN_V1_IMPORTS)) {
    assert.deepEqual(seenImports.get(name), expectedSig, `import signature drift on ${name}`)
  }

  // Exact 12 wasm_exports pin check
  const seenExports = Object.fromEntries(
    candidate.wasm_exports.map(e => [
      e.name,
      {
        kind: e.kind,
        params: (e.params ?? []).map(p => p.wasm_type),
        results: [...(e.results ?? [])],
      },
    ]),
  )
  assert.equal(candidate.wasm_exports.length, Object.keys(FROZEN_V1_EXPORTS).length)
  assert.deepEqual(seenExports, FROZEN_V1_EXPORTS)

  // Exact 9-subsystem consistency matrix & AX boundary pin check
  assert.equal(candidate.consistency_matrix.length, Object.keys(FROZEN_V1_CONSISTENCY_MATRIX).length)
  const bySubsystem = new Map(candidate.consistency_matrix.map(r => [r.subsystem_id, r]))
  for (const [sid, pin] of Object.entries(FROZEN_V1_CONSISTENCY_MATRIX)) {
    const row = bySubsystem.get(sid)
    assert.ok(row, `missing required subsystem ${sid}`)
    assert.equal(row.subsystem_name, pin.name, `name drift on ${sid}`)
    assert.equal(row.execution_owner, pin.owner, `execution_owner violation on ${sid}`)
    assert.equal(row.determinism_tier, pin.tier, `determinism_tier drift on ${sid}`)
    assert.deepEqual(row.kova_modules, pin.modules, `kova_modules drift on ${sid}`)
    for (const tok of pin.kovaTokens) {
      assert.ok(row.kova_authority_scope.includes(tok), `${sid} kova_authority_scope missing ${tok}`)
    }
    for (const tok of pin.hostTokens) {
      assert.ok(row.browser_host_scope.includes(tok), `${sid} browser_host_scope missing ${tok}`)
    }
  }

  // Independent sub-budget caps & total reconciliation check
  const budget = candidate.first_paint_budget
  assert.ok(budget.total_compressed_cap_bytes <= MAX_TOTAL_BYTES)
  assert.equal(budget.total_compressed_cap_kib * 1024, budget.total_compressed_cap_bytes)
  assert.ok(
    Number.isInteger(budget.cold_first_frame_cap_ms) &&
      budget.cold_first_frame_cap_ms > 0 &&
      budget.cold_first_frame_cap_ms < EXCLUSIVE_MAX_SLOW_4G_MS,
    `cold_first_frame_cap_ms (${budget.cold_first_frame_cap_ms}) must be < ${EXCLUSIVE_MAX_SLOW_4G_MS}`,
  )

  const comps = new Map(budget.byte_components.map(c => [c.component_id, c]))
  assert.equal(budget.byte_components.length, 5)
  assert.deepEqual(
    [...comps.keys()].sort(),
    [
      "headroom",
      "html_boot_shell_and_wgsl_uber_shader",
      "initial_latin_subset_font_and_metrics",
      "pure_kova_core_and_ui_wasm",
      "web_pal_js_host_loader",
    ],
  )
  const wasmComp = comps.get("pure_kova_core_and_ui_wasm")
  const htmlComp = comps.get("html_boot_shell_and_wgsl_uber_shader")
  const jsComp = comps.get("web_pal_js_host_loader")
  const fontComp = comps.get("initial_latin_subset_font_and_metrics")

  assert.ok(
    wasmComp.max_compressed_bytes <= MAX_WASM_BYTES,
    `Wasm sub-budget (${wasmComp.max_compressed_bytes}) exceeds 450 KiB (${MAX_WASM_BYTES})`,
  )
  assert.ok(htmlComp.max_compressed_bytes <= MAX_HTML_WGSL_BYTES)
  assert.ok(jsComp.max_compressed_bytes <= MAX_JS_LOADER_BYTES)
  assert.ok(
    htmlComp.max_compressed_bytes + jsComp.max_compressed_bytes <= MAX_GLUE_COMBINED_BYTES,
    `Combined glue (${htmlComp.max_compressed_bytes + jsComp.max_compressed_bytes}) exceeds 35 KiB (${MAX_GLUE_COMBINED_BYTES})`,
  )
  assert.equal(fontComp.default_mode_bytes, 0)
  assert.equal(fontComp.blocking_first_paint, false)
  assert.equal(fontComp.max_compressed_bytes, pfs.deterministic_subset_max_bytes)
  assert.ok(fontComp.max_compressed_bytes < EXCLUSIVE_MAX_SUBSET_FONT_BYTES)

  const maxSum = budget.byte_components.reduce((acc, c) => acc + c.max_compressed_bytes, 0)
  assert.equal(maxSum, budget.total_compressed_cap_bytes)
  assert.ok(maxSum <= MAX_TOTAL_BYTES)

  const defSum = budget.byte_components.reduce((acc, c) => acc + c.default_mode_bytes, 0)
  assert.equal(defSum, budget.default_mode_active_transfer_cap_bytes)

  // Mandatory latency profiles check: BOTH slow_4g_cold_gate AND broadband_fast_4g_cold_target
  const profiles = new Map(budget.target_profiles.map(p => [p.profile_id, p]))
  assert.equal(budget.target_profiles.length, 2)
  assert.deepEqual(
    [...profiles.keys()].sort(),
    ["broadband_fast_4g_cold_target", "slow_4g_cold_gate"],
    "both slow_4g_cold_gate and broadband_fast_4g_cold_target profiles are mandatory",
  )

  for (const [pid, prof] of profiles) {
    assert.deepEqual(Object.keys(prof.phases).sort(), [...REQUIRED_PHASES].sort())
    const phaseSum = REQUIRED_PHASES.reduce((acc, k) => {
      assert.ok(Number.isInteger(prof.phases[k]) && prof.phases[k] > 0)
      return acc + prof.phases[k]
    }, 0)
    assert.ok(phaseSum <= prof.total_cap_ms, `${pid} phase sum (${phaseSum}) > total_cap_ms (${prof.total_cap_ms})`)
    if (pid === "slow_4g_cold_gate") {
      assert.equal(prof.is_hard_ci_gate, true)
      assert.ok(
        prof.total_cap_ms < EXCLUSIVE_MAX_SLOW_4G_MS && phaseSum < EXCLUSIVE_MAX_SLOW_4G_MS,
        `slow_4g_cold_gate cap (${prof.total_cap_ms}) and sum (${phaseSum}) must be < ${EXCLUSIVE_MAX_SLOW_4G_MS}`,
      )
    } else if (pid === "broadband_fast_4g_cold_target") {
      assert.ok(
        prof.total_cap_ms <= MAX_BROADBAND_MS && phaseSum <= MAX_BROADBAND_MS,
        `broadband cap (${prof.total_cap_ms}) and sum (${phaseSum}) must be <= ${MAX_BROADBAND_MS}`,
      )
    }
  }
}

function encodeUleb128(value) {
  assert.ok(Number.isInteger(value) && value >= 0)
  const out = []
  let remaining = value
  do {
    let byte = remaining & 0x7f
    remaining >>>= 7
    if (remaining !== 0) byte |= 0x80
    out.push(byte)
  } while (remaining !== 0)
  return out
}

function encodeUtf8String(text) {
  const bytes = new TextEncoder().encode(text)
  return [...encodeUleb128(bytes.length), ...bytes]
}

function encodeSection(sectionId, payloadBytes) {
  return [sectionId, ...encodeUleb128(payloadBytes.length), ...payloadBytes]
}

// Synthesizes a Wasm module exclusively from the INDEPENDENT FROZEN_V1_* pin tables
// (never from candidate JSON!) to verify V8 binary ABI compilation and call linkage.
function buildFrozenOracleWasm() {
  const types = []
  const importEntries = []
  const constFor = t => {
    if (t === "i32") return [0x41, 0x01]
    if (t === "i64") return [0x42, 0x01]
    if (t === "f32") return [0x43, 0x00, 0x00, 0x80, 0x3f]
    if (t === "f64") return [0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x3f]
    throw new Error(`unsupported Wasm valtype ${t}`)
  }

  const frozenImportEntries = Object.entries(FROZEN_V1_IMPORTS)
  for (const [name, sig] of frozenImportEntries) {
    const paramOpcodes = sig.params.map(t => WASM_TYPE_OPCODES.get(t))
    const resultOpcodes = sig.results.map(t => WASM_TYPE_OPCODES.get(t))
    const typeIdx = types.length
    types.push([
      0x60,
      ...encodeUleb128(paramOpcodes.length),
      ...paramOpcodes,
      ...encodeUleb128(resultOpcodes.length),
      ...resultOpcodes,
    ])
    importEntries.push([
      ...encodeUtf8String("kova:web_pal"),
      ...encodeUtf8String(name),
      0x00,
      ...encodeUleb128(typeIdx),
    ])
  }

  const fnExports = Object.entries(FROZEN_V1_EXPORTS).filter(([, spec]) => spec.kind === "function")
  const fnTypeIndices = []
  const codeBodies = []

  for (const [expName, spec] of fnExports) {
    const paramOpcodes = spec.params.map(t => WASM_TYPE_OPCODES.get(t))
    const resultOpcodes = spec.results.map(t => WASM_TYPE_OPCODES.get(t))
    const typeIdx = types.length
    types.push([
      0x60,
      ...encodeUleb128(paramOpcodes.length),
      ...paramOpcodes,
      ...encodeUleb128(resultOpcodes.length),
      ...resultOpcodes,
    ])
    fnTypeIndices.push(typeIdx)

    const callAllImports = []
    if (expName === "kova_web_abi_version") {
      frozenImportEntries.forEach(([, impSig], impIdx) => {
        for (const pType of impSig.params) callAllImports.push(...constFor(pType))
        callAllImports.push(0x10, ...encodeUleb128(impIdx))
        if (impSig.results.length === 1) callAllImports.push(0x1a) // drop
      })
    }
    const retInstrs = spec.results.length === 1 ? constFor(spec.results[0]) : []
    const fnBody = [0x00, ...callAllImports, ...retInstrs, 0x0b]
    codeBodies.push([...encodeUleb128(fnBody.length), ...fnBody])
  }

  return new Uint8Array([
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    ...encodeSection(1, [...encodeUleb128(types.length), ...types.flat()]),
    ...encodeSection(2, [...encodeUleb128(importEntries.length), ...importEntries.flat()]),
    ...encodeSection(3, [...encodeUleb128(fnTypeIndices.length), ...fnTypeIndices.flatMap(encodeUleb128)]),
    ...encodeSection(5, [0x01, 0x01, 0x01, 0x10]),
    ...encodeSection(7, [
      ...encodeUleb128(1 + fnExports.length),
      ...encodeUtf8String("memory"), 0x02, 0x00,
      ...fnExports.flatMap(([name], i) => [
        ...encodeUtf8String(name),
        0x00,
        ...encodeUleb128(frozenImportEntries.length + i),
      ]),
    ]),
    ...encodeSection(10, [...encodeUleb128(codeBodies.length), ...codeBodies.flat()]),
  ])
}

function buildHostFromCandidate(candidate, callCounts = null) {
  const manifestImports = candidate.import_families.flatMap(f => f.imports)
  return Object.fromEntries(
    manifestImports.map(imp => [
      imp.name,
      (...args) => {
        assert.equal(args.length, imp.params.length)
        if (callCounts) callCounts.set(imp.name, (callCounts.get(imp.name) ?? 0) + 1)
        if (imp.results.length === 0) return undefined
        return imp.results[0] === "i64" ? 0n : 0
      },
    ]),
  )
}

test("canonical contracts/web-drawn & docs/web-self-drawn.md paths exist and deprecated paths are removed", () => {
  assert.equal(schema.$schema, "https://json-schema.org/draft/2020-12/schema")
  assert.equal(schema.$id, "https://kova.dev/contracts/web-drawn/web-pal-v1.schema.json")
  assert.equal(contract.$schema, "./web-pal-v1.schema.json")
  assert.ok(existsSync(docPath), "docs/web-self-drawn.md must exist")

  for (const deprecated of DEPRECATED_PATHS) {
    assert.equal(
      existsSync(join(rootDir, deprecated)),
      false,
      `deprecated path ${deprecated} must be completely removed`,
    )
  }

  const docText = readFileSync(docPath, "utf8")
  assert.ok(docText.includes("contracts/web-drawn/web-pal-v1.json"))
  assert.ok(docText.includes("contracts/web-drawn/web-pal-v1.schema.json"))

  const hostAbiBytes = readFileSync(join(rootDir, contract.frozen_c_host_abi.header_path))
  const hostSha = createHash("sha256").update(hostAbiBytes).digest("hex")
  assert.equal(hostSha, FROZEN_HOST_HEADER_SHA256)
})

test("kova:web_pal v1 manifest matches independent frozen v1 pin tables and V8 WebAssembly.Module oracle", () => {
  assertContractMatchesFrozenV1(contract)

  const compiled = new WebAssembly.Module(buildFrozenOracleWasm())
  const callCounts = new Map()
  const instance = new WebAssembly.Instance(compiled, {
    "kova:web_pal": buildHostFromCandidate(contract, callCounts),
  })
  assert.equal(instance.exports.kova_web_abi_version(), 1)
  assert.equal(callCounts.size, 35, "all 35 frozen kova:web_pal imports executed through V8 call typing")
  assert.ok(instance.exports.memory instanceof WebAssembly.Memory)
})

test("memory.grow fresh-buffer lookup survives buffer detachment across caller_allocated_out_buf copies", () => {
  const memory = new WebAssembly.Memory({initial: 1, maximum: 8})
  const staleBeforeGrow = new Uint8Array(memory.buffer)
  const payload = new TextEncoder().encode("KVT1-memory-grow-safe")

  const copyOutSafe = (dstPtr, dstLen) => {
    const buf = memory.buffer
    if (!dstPtr || (dstPtr >>> 0) + (dstLen >>> 0) > buf.byteLength) return -3
    new Uint8Array(buf, dstPtr >>> 0, dstLen >>> 0).set(payload)
    return 0
  }

  memory.grow(2)
  assert.equal(staleBeforeGrow.byteLength, 0)
  assert.equal(copyOutSafe(70000, payload.length), 0)
  assert.deepEqual(new Uint8Array(memory.buffer, 70000, payload.length), payload)
  assert.equal(copyOutSafe(0, payload.length), -3)
  assert.equal(copyOutSafe(memory.buffer.byteLength - 4, payload.length), -3)
})

test("first-paint JS loader and its static dependencies fit the frozen 27 KiB gzip budget", () => {
  const budget = contract.first_paint_budget
  const jsLoaderCap = Math.min(
    budget.byte_components.find(c => c.component_id === "web_pal_js_host_loader").max_compressed_bytes,
    MAX_JS_LOADER_BYTES,
  )

  const runtimeDir = join(rootDir, "web/runtime")
  const pkg = JSON.parse(readFileSync(join(runtimeDir, "package.json"), "utf8"))
  const entries = ["boot", "wasm-mem", "input", "ime", "canvas", "shader"]
  const measured = budget.js_runtime_measured_files
  const files = measured.map(rel => join(rootDir, rel))
  for (const entry of entries) {
    const file = pkg.exports["./" + entry]
    assert.ok(pkg.files.includes(file.slice(2)), file + " must ship")
    assert.ok(files.includes(join(runtimeDir, file)), file + " missing from loader budget")
  }

  // Use Node's ESM parser so minified imports and re-exports count, but import() stays lazy.
  // VM modules require a startup flag even when the test runner has none.
  execFileSync(process.execPath, ["--experimental-vm-modules", "--input-type=module", "-e", `
    import {SourceTextModule} from "node:vm"
    import {readFileSync} from "node:fs"
    import {pathToFileURL} from "node:url"
    const urls = new Set(process.argv.slice(1).map(file => pathToFileURL(file).href))
    for (const url of urls) {
      const mod = new SourceTextModule(readFileSync(new URL(url), "utf8"))
      for (const spec of mod.dependencySpecifiers) {
        if (!urls.has(new URL(spec, url).href)) {
          throw new Error(spec + " imported by " + url + " missing from loader budget")
        }
      }
    }
  `, ...files], {stdio: "pipe"})

  const gzipBytes = files.reduce((sum, file) => sum + gzipSync(readFileSync(file), {level: 9}).length, 0)
  assert.ok(gzipBytes <= jsLoaderCap, `loader gzip ${gzipBytes} B exceeds ${jsLoaderCap} B`)
})

test("negative contract mutations fail closed across ABI pins, V8 linkage, sub-budgets, profiles, AX ownership, and < boundaries", () => {
  const compiledOracle = new WebAssembly.Module(buildFrozenOracleWasm())

  const expectRejected = (label, mutate) => {
    const copy = structuredClone(contract)
    mutate(copy)
    assert.throws(
      () => assertContractMatchesFrozenV1(copy),
      undefined,
      `negative case ${label} unexpectedly passed`,
    )
  }

  // BLOCK 2: delete web_pal_surface_destroy, change web_pal_monotonic_ns -> i32, swap OK/PENDING error codes
  expectRejected("delete web_pal_surface_destroy", c => {
    const surf = c.import_families.find(f => f.family_id === "surface")
    surf.imports = surf.imports.filter(i => i.name !== "web_pal_surface_destroy")
  })
  {
    const missingDestroy = structuredClone(contract)
    const surf = missingDestroy.import_families.find(f => f.family_id === "surface")
    surf.imports = surf.imports.filter(i => i.name !== "web_pal_surface_destroy")
    assert.throws(
      () => new WebAssembly.Instance(compiledOracle, {"kova:web_pal": buildHostFromCandidate(missingDestroy)}),
      WebAssembly.LinkError,
    )
  }

  expectRejected("web_pal_monotonic_ns return i32", c => {
    const clk = c.import_families.find(f => f.family_id === "clock_vsync")
    clk.imports.find(i => i.name === "web_pal_monotonic_ns").results = ["i32"]
  })
  {
    const wrongReturn = structuredClone(contract)
    const clk = wrongReturn.import_families.find(f => f.family_id === "clock_vsync")
    clk.imports.find(i => i.name === "web_pal_monotonic_ns").results = ["i32"]
    const inst = new WebAssembly.Instance(compiledOracle, {"kova:web_pal": buildHostFromCandidate(wrongReturn)})
    assert.throws(() => inst.exports.kova_web_abi_version(), TypeError)
  }

  expectRejected("swap WEB_PAL_OK and WEB_PAL_PENDING codes", c => {
    const ok = c.error_codes.find(e => e.name === "WEB_PAL_OK")
    const pending = c.error_codes.find(e => e.name === "WEB_PAL_PENDING")
    ;[ok.code, pending.code] = [pending.code, ok.code]
  })
  expectRejected("swap capability bitmasks", c => {
    ;[c.capabilities_bitmask[0].name, c.capabilities_bitmask[1].name] = [
      c.capabilities_bitmask[1].name,
      c.capabilities_bitmask[0].name,
    ]
  })

  // BLOCK 3: total unchanged Wasm 451 KiB, total unchanged glue 36 KiB, broadband 2000 ms,
  // delete Slow 4G profile, tamper ALL 9 subsystems (including Accessibility / VirtualAX owner & boundary)
  expectRejected("total unchanged Wasm 451 KiB", c => {
    const byId = Object.fromEntries(c.first_paint_budget.byte_components.map(x => [x.component_id, x]))
    byId.pure_kova_core_and_ui_wasm.max_compressed_bytes += 1024
    byId.headroom.max_compressed_bytes -= 1024
  })
  expectRejected("total unchanged glue 36 KiB", c => {
    const byId = Object.fromEntries(c.first_paint_budget.byte_components.map(x => [x.component_id, x]))
    byId.web_pal_js_host_loader.max_compressed_bytes += 1024
    byId.headroom.max_compressed_bytes -= 1024
  })
  expectRejected("broadband cap and phase sum both raised to 2000 ms", c => {
    const bb = c.first_paint_budget.target_profiles.find(p => p.profile_id === "broadband_fast_4g_cold_target")
    bb.total_cap_ms = 2000
    bb.phases.fetch = 1490
  })
  expectRejected("delete slow_4g_cold_gate profile", c => {
    c.first_paint_budget.target_profiles = c.first_paint_budget.target_profiles.filter(
      p => p.profile_id !== "slow_4g_cold_gate",
    )
  })
  expectRejected("tamper Accessibility / VirtualAX Pure-Kova semantic boundary", c => {
    c.consistency_matrix.find(r => r.subsystem_id === "accessibility_virtual_ax").kova_authority_scope =
      "DOM scraping builds AX tree"
  })
  for (const [sid, pin] of Object.entries(FROZEN_V1_CONSISTENCY_MATRIX)) {
    const flipped = pin.owner === "pure_kova_wasm" ? "browser_host_pal" : "pure_kova_wasm"
    expectRejected(`flip execution_owner on ${sid}`, c => {
      c.consistency_matrix.find(r => r.subsystem_id === sid).execution_owner = flipped
    })
  }

  // BLOCK 4: strict less-than (<) boundary cases (wgsl_loc = 200, subset_font_bytes = 32768, slow_4g_ms = 5000)
  expectRejected("wgsl_loc == 200 boundary", c => {
    c.graphics_pipeline.wgsl_uber_shader_max_lines = 200
  })
  expectRejected("subset_font_bytes == 32768 boundary", c => {
    c.progressive_font_strategy.deterministic_subset_max_bytes = 32768
    c.progressive_font_strategy.progressive_shards[0].max_compressed_bytes = 32768
    const byId = Object.fromEntries(c.first_paint_budget.byte_components.map(x => [x.component_id, x]))
    byId.initial_latin_subset_font_and_metrics.max_compressed_bytes = 32768
    byId.headroom.max_compressed_bytes = 33792
  })
  expectRejected("slow_4g phase sum == 5000 ms boundary", c => {
    c.first_paint_budget.cold_first_frame_cap_ms = 5000
    const s4g = c.first_paint_budget.target_profiles.find(p => p.profile_id === "slow_4g_cold_gate")
    s4g.total_cap_ms = 5000
    s4g.phases.fetch = 3700
  })
  expectRejected("slow_4g total_cap_ms == 5000 ms boundary", c => {
    c.first_paint_budget.target_profiles.find(p => p.profile_id === "slow_4g_cold_gate").total_cap_ms = 5000
  })
})

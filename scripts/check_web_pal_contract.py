#!/usr/bin/env python3
"""Validate frozen kova:web_pal v1 schema, independent ABI pin table, red-line matrix, and <=550KB/<5s budget (KOV-1612)."""

from __future__ import annotations

import argparse
import copy
import gzip
import hashlib
import json
import math
import re
import sys
from pathlib import Path

sys.dont_write_bytecode = True

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SCHEMA = ROOT / "contracts" / "web-drawn" / "web-pal-v1.schema.json"
DEFAULT_CONTRACT = ROOT / "contracts" / "web-drawn" / "web-pal-v1.json"
DEFAULT_DOC = ROOT / "docs" / "web-self-drawn.md"

DEPRECATED_PATHS = (
    "contracts/web-pal-v1.json",
    "contracts/web-pal-v1.schema.json",
    "docs/adr-0001-kov-1612-web-pal-self-drawn-w0.md",
)

VALID_WASM_TYPES = {"i32", "i64", "f32", "f64"}
FROZEN_HOST_HEADER_SHA256 = "ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702"

FROZEN_REQUIRED_TOP_KEYS = {
    "id",
    "schema_version",
    "issue",
    "milestone",
    "status",
    "frozen_date",
    "wasm_target",
    "import_namespace",
    "companion_namespaces",
    "forbidden_import_namespaces",
    "abi_version",
    "frozen_c_host_abi",
    "wasm_value_types",
    "memory_contract",
    "error_codes",
    "capabilities_bitmask",
    "graphics_pipeline",
    "progressive_font_strategy",
    "import_families",
    "wasm_exports",
    "consistency_matrix",
    "first_paint_budget",
}
FROZEN_ALLOWED_TOP_KEYS = FROZEN_REQUIRED_TOP_KEYS | {"$schema"}

# Independent hard byte & latency boundaries (never trusted from candidate JSON or candidate schema).
MAX_TOTAL_BYTES = 550 * 1024                  # <= 563,200 B (550 KiB)
MAX_WASM_BYTES = 450 * 1024                   # <= 460,800 B (450 KiB)
MAX_GLUE_COMBINED_BYTES = 35 * 1024           # <= 35,840 B (35 KiB: HTML/WGSL + web_pal JS loader)
MAX_HTML_WGSL_BYTES = 8 * 1024                # <= 8,192 B (8 KiB)
MAX_JS_LOADER_BYTES = 27 * 1024               # <= 27,648 B (27 KiB)
EXCLUSIVE_MAX_SUBSET_FONT_BYTES = 32 * 1024   # Strictly < 32,768 B (max 32,767 B)
EXPECTED_DEFAULT_FONT_BYTES = 0               # Strictly == 0 B in default HostSystemFont mode
EXCLUSIVE_MAX_WGSL_LINES = 200                # Strictly < 200 LOC (max 199 LOC)
EXCLUSIVE_MAX_SLOW_4G_MS = 5000               # Strictly < 5000 ms (max 4999 ms)
MAX_BROADBAND_MS = 1800                       # <= 1800 ms on regular/broadband network

REQUIRED_LATENCY_PHASES = (
    "fetch",
    "wasm_compile_instantiate",
    "font_bootstrap",
    "first_layout_and_tape",
    "first_gpu_present",
)

# ---------------------------------------------------------------------------
# Frozen Expected v1 Pin Tables (completely independent of candidate JSON)
# ---------------------------------------------------------------------------

FROZEN_V1_ERROR_CODES: dict[str, int] = {
    "WEB_PAL_OK": 0,
    "WEB_PAL_PENDING": -1,
    "WEB_PAL_ERR_INVALID_ARG": -2,
    "WEB_PAL_ERR_OUT_OF_BOUNDS": -3,
    "WEB_PAL_ERR_STALE_HANDLE": -4,
    "WEB_PAL_ERR_UNSUPPORTED": -5,
    "WEB_PAL_ERR_DEVICE_LOST": -6,
    "WEB_PAL_ERR_PERMISSION_DENIED": -7,
    "WEB_PAL_ERR_EXCEEDS_LIMIT": -8,
    "WEB_PAL_ERR_BUSY_HUMAN_IME": -9,
}

# name -> (bit, mask_u32, required_baseline)
FROZEN_V1_CAPABILITIES: dict[str, tuple[int, int, bool]] = {
    "CAP_WEBGPU_SDF_PRIMARY": (0, 0x0001, False),
    "CAP_OFFSCREEN_ZERO_COPY_ATLAS": (1, 0x0002, False),
    "CAP_CANVAS2D_FALLBACK": (2, 0x0004, True),
    "CAP_PARTIAL_DAMAGE_PRESENT": (3, 0x0008, True),
    "CAP_RING_SCROLL_MONO_GRID": (4, 0x0010, False),
    "CAP_FRACTIONAL_DPR": (5, 0x0020, True),
    "CAP_HOST_FONT_METRICS": (6, 0x0040, True),
    "CAP_PROGRESSIVE_FONT_STREAMING": (7, 0x0080, True),
    "CAP_HIDDEN_TEXTAREA_IME": (8, 0x0100, True),
    "CAP_ASYNC_CLIPBOARD_KVT1": (9, 0x0200, False),
    "CAP_DRAG_DROP_KVT1": (10, 0x0400, True),
    "CAP_IMAGE_BITMAP_CODEC": (11, 0x0800, True),
    "CAP_VIRTUAL_AX_OVERLAY": (12, 0x1000, True),
    "CAP_SHARED_WGSL_SURFACE": (13, 0x2000, False),
}

# name -> (family_id, ordered_param_types, ordered_result_types, ordered_slice_tuples)
FROZEN_V1_IMPORTS: dict[
    str,
    tuple[str, tuple[str, ...], tuple[str, ...], tuple[tuple[str, str, int, str], ...]],
] = {
    # Family A: surface (10)
    "web_pal_query_capabilities": ("surface", (), ("i32",), ()),
    "web_pal_surface_create": ("surface", ("i32", "f32", "f32", "f32", "i32"), ("i64",), ()),
    "web_pal_surface_resize": ("surface", ("i64", "f32", "f32", "f32"), ("i32",), ()),
    "web_pal_surface_submit_tape": (
        "surface",
        ("i64", "i64", "i32", "i32", "i32", "i32", "i32", "i32", "i32", "i32"),
        ("i32",),
        (
            ("tape_ptr", "tape_len", 1, "transient_borrow_during_call"),
            ("slots_ptr", "slot_count", 4, "transient_borrow_during_call"),
            ("damage_ptr", "damage_count", 16, "transient_borrow_during_call"),
            ("scroll_blit_ptr", "scroll_blit_count", 24, "transient_borrow_during_call"),
        ),
    ),
    "web_pal_surface_present": ("surface", ("i64", "i64"), ("i32",), ()),
    "web_pal_surface_recover_device": ("surface", ("i64",), ("i64",), ()),
    "web_pal_surface_destroy": ("surface", ("i64",), ("i32",), ()),
    "web_pal_image_decode_async": (
        "surface",
        ("i32", "i32", "i32"),
        ("i32",),
        (("src_ptr", "src_len", 1, "transient_borrow_during_call"),),
    ),
    "web_pal_image_poll": (
        "surface",
        ("i32", "i32", "i32"),
        ("i32",),
        (("out_meta_ptr", "out_meta_cap", 1, "caller_allocated_out_buf"),),
    ),
    "web_pal_image_destroy": ("surface", ("i32",), ("i32",), ()),
    # Family B: clock_vsync (5)
    "web_pal_monotonic_ns": ("clock_vsync", (), ("i64",), ()),
    "web_pal_request_animation_frame": ("clock_vsync", ("i64", "i64"), ("i32",), ()),
    "web_pal_cancel_animation_frame": ("clock_vsync", ("i32",), ("i32",), ()),
    "web_pal_schedule_timeout_ms": ("clock_vsync", ("i64", "i32"), ("i32",), ()),
    "web_pal_cancel_timeout": ("clock_vsync", ("i32",), ("i32",), ()),
    # Family C: input_ime_transfer (10)
    "web_pal_pointer_set_capture": ("input_ime_transfer", ("i64", "i32", "i32"), ("i32",), ()),
    "web_pal_set_cursor_icon": ("input_ime_transfer", ("i64", "i32"), ("i32",), ()),
    "web_pal_ime_sync_proxy": (
        "input_ime_transfer",
        ("i64", "i64", "i32", "f32", "f32", "f32", "f32", "f32"),
        ("i32",),
        (),
    ),
    "web_pal_ime_clear_preedit": ("input_ime_transfer", ("i64", "i64"), ("i32",), ()),
    "web_pal_transfer_write": (
        "input_ime_transfer",
        ("i32", "i32", "i32"),
        ("i32",),
        (("kvt1_ptr", "kvt1_len", 1, "transient_borrow_during_call"),),
    ),
    "web_pal_transfer_read": ("input_ime_transfer", ("i32", "i32"), ("i32",), ()),
    "web_pal_transfer_poll": ("input_ime_transfer", ("i32",), ("i64",), ()),
    "web_pal_transfer_copy": (
        "input_ime_transfer",
        ("i32", "i32", "i32"),
        ("i32",),
        (("dst_ptr", "dst_len", 1, "caller_allocated_out_buf"),),
    ),
    "web_pal_transfer_destroy": ("input_ime_transfer", ("i32",), (), ()),
    "web_pal_drag_start": (
        "input_ime_transfer",
        ("i64", "i32", "i32", "i32"),
        ("i32",),
        (("kvt1_ptr", "kvt1_len", 1, "transient_borrow_during_call"),),
    ),
    # Family D: font_text (6)
    "web_pal_font_query_grid_metrics": (
        "font_text",
        ("i64", "i32", "i32", "f32", "f32", "i32", "i32", "i32"),
        ("i32",),
        (
            ("family_ptr", "family_len", 1, "transient_borrow_during_call"),
            ("out_metrics_ptr", "out_metrics_cap", 1, "caller_allocated_out_buf"),
        ),
    ),
    "web_pal_font_measure_clusters": (
        "font_text",
        ("i64", "i32", "i32", "i32", "i32", "i32", "i32"),
        ("i32",),
        (
            ("utf8_ptr", "utf8_len", 1, "transient_borrow_during_call"),
            ("cluster_ends_ptr", "cluster_count", 4, "transient_borrow_during_call"),
            ("out_advances_ptr", "out_advances_count", 4, "caller_allocated_out_buf"),
        ),
    ),
    "web_pal_font_shape_complex_span": (
        "font_text",
        ("i64", "i32", "i32", "i32", "i32", "i32"),
        ("i32",),
        (
            ("utf8_ptr", "utf8_len", 1, "transient_borrow_during_call"),
            ("out_cells_ptr", "out_cells_cap", 28, "caller_allocated_out_buf"),
        ),
    ),
    "web_pal_font_raster_glyph_atlas": (
        "font_text",
        ("i64", "i64", "i32", "i32", "f32", "f32", "i32", "i32"),
        ("i32",),
        (
            ("utf8_ptr", "utf8_len", 1, "transient_borrow_during_call"),
            ("out_uv_ptr", "out_uv_cap", 1, "caller_allocated_out_buf"),
        ),
    ),
    "web_pal_font_stream_subset": (
        "font_text",
        ("i32", "i32", "i32", "i32", "i32"),
        ("i32",),
        (
            ("family_ptr", "family_len", 1, "transient_borrow_during_call"),
            ("url_ptr", "url_len", 1, "transient_borrow_during_call"),
        ),
    ),
    "web_pal_font_stream_poll": ("font_text", ("i32",), ("i32",), ()),
    # Family E: virtual_ax (4)
    "web_pal_vax_is_active": ("virtual_ax", ("i64",), ("i32",), ()),
    "web_pal_vax_sync_tree": (
        "virtual_ax",
        ("i64", "i64", "i32", "i32", "i32"),
        ("i32",),
        (("vax_batch_ptr", "vax_batch_len", 1, "transient_borrow_during_call"),),
    ),
    "web_pal_vax_announce_live": (
        "virtual_ax",
        ("i64", "i32", "i32", "i32"),
        ("i32",),
        (("utf8_ptr", "utf8_len", 1, "transient_borrow_during_call"),),
    ),
    "web_pal_vax_clear": ("virtual_ax", ("i64",), ("i32",), ()),
}

# name -> (kind, ordered_param_types, ordered_result_types)
FROZEN_V1_EXPORTS: dict[str, tuple[str, tuple[str, ...], tuple[str, ...]]] = {
    "memory": ("memory", (), ()),
    "kova_web_abi_version": ("function", (), ("i32",)),
    "kova_web_scratch_ptr": ("function", (), ("i32",)),
    "kova_web_scratch_cap": ("function", (), ("i32",)),
    "kova_web_app_init": ("function", ("i32", "f32", "f32", "f32", "i32"), ("i64",)),
    "kova_web_on_vsync": ("function", ("i64", "i64", "i64"), ("i32",)),
    "kova_web_on_resize": ("function", ("i64", "f32", "f32", "f32"), ("i32",)),
    "kova_web_on_pointer": (
        "function",
        ("i64", "i64", "i32", "i32", "i32", "f32", "f32", "i32"),
        ("i32",),
    ),
    "kova_web_on_wheel": (
        "function",
        ("i64", "i64", "f32", "f32", "f32", "f32", "i32", "i32"),
        ("i32",),
    ),
    "kova_web_on_key": (
        "function",
        ("i64", "i64", "i64", "i32", "i32", "i32", "i32"),
        ("i32",),
    ),
    "kova_web_on_ime": ("function", ("i64", "i64", "i64", "i32", "i32"), ("i32",)),
    "kova_web_on_focus_lost": ("function", ("i64", "i64"), ("i32",)),
}

# subsystem_id -> (subsystem_name, execution_owner, determinism_tier, required_modules, kova_scope_tokens, host_scope_tokens)
FROZEN_V1_CONSISTENCY_MATRIX: dict[
    str,
    tuple[str, str, str, tuple[str, ...], tuple[str, ...], tuple[str, ...]],
] = {
    "reactive_graph_and_controller": (
        "ReactiveGraph & Controller[T]",
        "pure_kova_wasm",
        "bit_exact_cross_platform",
        ("x/app/scope.kova", "x/ui/store/snapshot_signal.kova", "x/ui/drawn_component.kova"),
        ("Controller[T]", "AppScopes", "Pure-Kova Wasm"),
        ("requestAnimationFrame", "zero reactive graph state"),
    ),
    "flex_grid_layout": (
        "Flex/Grid Layout",
        "pure_kova_wasm",
        "bit_exact_cross_platform",
        (
            "x/infra/compositor/scene_core.kova",
            "x/ui/surfaces/sum_tree.kova",
            "x/ui/surfaces/variable_list.kova",
            "x/ui/workbench/dock_model.kova",
        ),
        ("SceneCore", "SumTree", "16x16 CSR"),
        ("ResizeObserver", "devicePixelRatio"),
    ),
    "uax_and_text_layout": (
        "UAX #9/#14/#29 & Text Layout",
        "pure_kova_wasm",
        "strut_locked_dual_tier",
        (
            "x/ui/text_shaper.kova",
            "x/ui/paragraph_shaper.kova",
            "x/ui/text_mapping.kova",
            "x/infra/text/unicode_grapheme.kova",
            "x/infra/text/unicode_linebreak.kova",
            "x/infra/text/unicode_bidi.kova",
        ),
        ("ParaStrutMetrics", "PureParagraphCache", "PureBoxAwareImeGeometry"),
        ("OffscreenCanvas", "FontFace"),
    ),
    "display_list_rendertape_and_damage": (
        "DisplayList / RenderTape & Damage",
        "pure_kova_wasm",
        "bit_exact_cross_platform",
        (
            "x/infra/render/tape.kova",
            "x/infra/render/display_list.kova",
            "x/infra/render/damage.kova",
            "x/ui/paint.kova",
            "x/ui/retained_recording.kova",
        ),
        ("31-opcode", "RenderTape", "VersionedPaintSlot"),
        ("Stateless frame consumer", "DamageRectPx"),
    ),
    "scroll_domain": (
        "ScrollDomain",
        "pure_kova_wasm",
        "bit_exact_cross_platform",
        (
            "x/ui/scroll_domain.kova",
            "x/ui/surfaces/viewport_session.kova",
            "x/infra/render/mono_grid_pal.kova",
        ),
        ("IndependentScrollDomain", "ViewportSessionManager", "HOLD_IME_COMPOSITION"),
        ("WheelEvent", "ScrollBlitDesc"),
    ),
    "ime_composition": (
        "IME Composition",
        "browser_host_pal",
        "protocol_fenced_host_delegated",
        (
            "x/infra/platform/input_ime_router.kova",
            "x/ui/paragraph_shaper.kova",
            "x/ui/text_mapping.kova",
        ),
        ("InputImeRouter", "focus_generation", "ActiveImePreemptBlocked"),
        ("hidden <textarea>", "ime_candidate_anchor"),
    ),
    "clipboard_transfer": (
        "Clipboard/Transfer",
        "browser_host_pal",
        "protocol_fenced_host_delegated",
        ("src/view_backend/web_transfer.mjs",),
        ("AsyncClipboardService", "64 KiB", "EmptySelectionCopyPolicy.NoOp"),
        ("navigator.clipboard", "KVT1"),
    ),
    "accessibility_virtual_ax": (
        "Accessibility / VirtualAX",
        "browser_host_pal",
        "viewport_bounded_host_delegated",
        (
            "x/ui/cdp_dom_ax.kova",
            "web/runtime/kova-ui-a11y.mjs",
            "web/runtime/kova-ui-agent.mjs",
        ),
        ("AccessibilityState.project_on_demand", "VirtualAxSubtree", "<= 256"),
        ("kova-ui-a11y.mjs", "pointer-events:none", "kova-ui-agent.mjs"),
    ),
    "gpu_raster_backend": (
        "GPU / Raster Backend",
        "browser_host_pal",
        "perceptual_ssim_locked",
        ("x/infra/platform/surface_slot.kova", "web/runtime/kova-ui-shader.mjs"),
        ("SurfaceSlot", "BoundedSurfacePresenter", "DeviceLost"),
        ("WGSL SDF", "copyExternalImageToTexture", "Canvas2D fallback"),
    ),
}

FROZEN_BYTE_COMPONENT_CAPS: dict[str, int] = {
    "pure_kova_core_and_ui_wasm": MAX_WASM_BYTES,
    "html_boot_shell_and_wgsl_uber_shader": MAX_HTML_WGSL_BYTES,
    "web_pal_js_host_loader": MAX_JS_LOADER_BYTES,
    "initial_latin_subset_font_and_metrics": EXCLUSIVE_MAX_SUBSET_FONT_BYTES - 1,
    "headroom": MAX_TOTAL_BYTES,
}


class DuplicateKeyError(ValueError):
    pass


def _unique_object_pairs(pairs: list[tuple[str, object]]) -> dict[str, object]:
    out: dict[str, object] = {}
    for k, v in pairs:
        if k in out:
            raise DuplicateKeyError(f"duplicate JSON key: {k!r}")
        out[k] = v
    return out


def load_json_strict(path: Path) -> dict[str, object]:
    return json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=_unique_object_pairs)


def canonical_json(value: object) -> str:
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"), allow_nan=False)


def json_equal(a: object, b: object) -> bool:
    return canonical_json(a) == canonical_json(b)


def matches_json_type(value: object, expected: str) -> bool:
    if expected == "null":
        return value is None
    if expected == "boolean":
        return isinstance(value, bool)
    if expected == "integer":
        return isinstance(value, int) and not isinstance(value, bool)
    if expected == "number":
        return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)
    if expected == "string":
        return isinstance(value, str)
    if expected == "array":
        return isinstance(value, list)
    if expected == "object":
        return isinstance(value, dict)
    return False


class Draft202012Validator:
    """Self-contained JSON Schema Draft 2020-12 subset validator (zero third-party dependencies)."""

    def __init__(self, schema: dict[str, object]) -> None:
        self.schema = schema

    def validate(self, instance: object) -> list[str]:
        errors: list[str] = []
        self._check(instance, self.schema, "$", errors)
        return errors

    def _resolve_ref(self, ref: str) -> dict[str, object]:
        if not ref.startswith("#/"):
            raise ValueError(f"unsupported external $ref: {ref}")
        node: object = self.schema
        for part in ref[2:].split("/"):
            key = part.replace("~1", "/").replace("~0", "~")
            assert isinstance(node, dict), f"cannot traverse {ref}"
            node = node[key]
        assert isinstance(node, dict)
        return node

    def _probe(self, instance: object, subschema: object, path: str) -> list[str]:
        errs: list[str] = []
        self._check(instance, subschema, path, errs)
        return errs

    def _check(self, instance: object, schema: object, path: str, errors: list[str]) -> None:
        if schema is True:
            return
        if schema is False:
            errors.append(f"{path}: forbidden by false schema")
            return
        if not isinstance(schema, dict):
            errors.append(f"{path}: invalid schema node")
            return

        if "$ref" in schema:
            self._check(instance, self._resolve_ref(str(schema["$ref"])), path, errors)
            return

        if "const" in schema and not json_equal(instance, schema["const"]):
            errors.append(f"{path}: expected const {canonical_json(schema['const'])}, got {canonical_json(instance)}")
            return

        if "enum" in schema:
            enum_vals = schema["enum"]
            assert isinstance(enum_vals, list)
            if not any(json_equal(instance, item) for item in enum_vals):
                errors.append(f"{path}: {canonical_json(instance)} not in enum {canonical_json(enum_vals)}")
                return

        if "type" in schema:
            t_spec = schema["type"]
            allowed = [t_spec] if isinstance(t_spec, str) else list(t_spec)  # type: ignore[arg-type]
            if not any(matches_json_type(instance, t) for t in allowed):
                errors.append(f"{path}: expected type {'|'.join(allowed)}, got {type(instance).__name__}")
                return

        if isinstance(instance, str):
            if "minLength" in schema and len(instance) < int(schema["minLength"]):  # type: ignore[arg-type]
                errors.append(f"{path}: string length {len(instance)} < minLength {schema['minLength']}")
            if "maxLength" in schema and len(instance) > int(schema["maxLength"]):  # type: ignore[arg-type]
                errors.append(f"{path}: string length {len(instance)} > maxLength {schema['maxLength']}")
            if "pattern" in schema and re.search(str(schema["pattern"]), instance) is None:
                errors.append(f"{path}: {instance!r} does not match pattern {schema['pattern']!r}")

        if isinstance(instance, (int, float)) and not isinstance(instance, bool):
            if "minimum" in schema and instance < float(schema["minimum"]):  # type: ignore[arg-type]
                errors.append(f"{path}: {instance} < minimum {schema['minimum']}")
            if "maximum" in schema and instance > float(schema["maximum"]):  # type: ignore[arg-type]
                errors.append(f"{path}: {instance} > maximum {schema['maximum']}")
            if "exclusiveMinimum" in schema and instance <= float(schema["exclusiveMinimum"]):  # type: ignore[arg-type]
                errors.append(f"{path}: {instance} <= exclusiveMinimum {schema['exclusiveMinimum']}")
            if "exclusiveMaximum" in schema and instance >= float(schema["exclusiveMaximum"]):  # type: ignore[arg-type]
                errors.append(f"{path}: {instance} >= exclusiveMaximum {schema['exclusiveMaximum']}")

        if isinstance(instance, list):
            if "minItems" in schema and len(instance) < int(schema["minItems"]):  # type: ignore[arg-type]
                errors.append(f"{path}: array len {len(instance)} < minItems {schema['minItems']}")
            if "maxItems" in schema and len(instance) > int(schema["maxItems"]):  # type: ignore[arg-type]
                errors.append(f"{path}: array len {len(instance)} > maxItems {schema['maxItems']}")
            if schema.get("uniqueItems"):
                rendered = [canonical_json(item) for item in instance]
                if len(rendered) != len(set(rendered)):
                    errors.append(f"{path}: duplicate items violate uniqueItems")
            if "items" in schema:
                item_schema = schema["items"]
                for idx, elem in enumerate(instance):
                    self._check(elem, item_schema, f"{path}[{idx}]", errors)

        if isinstance(instance, dict):
            props = schema.get("properties", {})
            assert isinstance(props, dict)
            for req in schema.get("required", []):  # type: ignore[union-attr]
                if req not in instance:
                    errors.append(f"{path}: missing required key {req!r}")
            additional = schema.get("additionalProperties", True)
            for k, v in instance.items():
                child_path = f"{path}.{k}"
                if k in props:
                    self._check(v, props[k], child_path, errors)
                elif additional is False:
                    errors.append(f"{path}: unexpected additional property {k!r}")
                elif isinstance(additional, dict):
                    self._check(v, additional, child_path, errors)

        if "allOf" in schema:
            for idx, sub in enumerate(schema["allOf"]):  # type: ignore[arg-type]
                self._check(instance, sub, f"{path}<allOf:{idx}>", errors)

        if "if" in schema:
            cond_ok = not self._probe(instance, schema["if"], path)
            branch = schema.get("then" if cond_ok else "else")
            if branch is not None:
                self._check(instance, branch, path, errors)


def gzip_size_deterministic(data: bytes) -> int:
    return len(gzip.compress(data, compresslevel=9, mtime=0))


def validate_contract_semantics(
    contract: dict[str, object],
    schema: dict[str, object],
    repo_root: Path,
    check_repo_files: bool = True,
) -> tuple[list[str], dict[str, object]]:
    errors: list[str] = []
    summary: dict[str, object] = {}

    validator = Draft202012Validator(schema)
    errors.extend(validator.validate(contract))

    if not isinstance(contract, dict):
        errors.append("contract root must be an object")
        return errors, summary

    missing_top = sorted(FROZEN_REQUIRED_TOP_KEYS - set(contract.keys()))
    extra_top = sorted(set(contract.keys()) - FROZEN_ALLOWED_TOP_KEYS)
    if missing_top:
        errors.append(f"missing required top-level keys: {missing_top}")
        return errors, summary
    if extra_top:
        errors.append(f"unapproved top-level keys: {extra_top}")

    # 1. Path & frozen C11 host header SHA-256 parity checks.
    if contract.get("id") != "kova.ui.web_pal.v1":
        errors.append("id must be 'kova.ui.web_pal.v1'")
    if contract.get("import_namespace") != "kova:web_pal":
        errors.append("import_namespace must be 'kova:web_pal'")
    if contract.get("abi_version") != 1:
        errors.append("abi_version must be 1")
    if contract.get("wasm_target") != "wasm32-unknown-unknown":
        errors.append("wasm_target must be 'wasm32-unknown-unknown'")

    frozen = contract["frozen_c_host_abi"]
    assert isinstance(frozen, dict)
    if frozen.get("sha256") != FROZEN_HOST_HEADER_SHA256 or frozen.get("modified") is not False:
        errors.append(f"frozen_c_host_abi must remain unmodified at {FROZEN_HOST_HEADER_SHA256}")

    if check_repo_files:
        for old_rel in DEPRECATED_PATHS:
            if (repo_root / old_rel).exists():
                errors.append(f"deprecated pre-R1 deliverable path must not exist: {old_rel}")
        if not DEFAULT_DOC.is_file():
            errors.append("missing canonical design document: docs/web-self-drawn.md")
        else:
            doc_text = DEFAULT_DOC.read_text(encoding="utf-8")
            if "contracts/web-drawn/web-pal-v1.json" not in doc_text:
                errors.append("docs/web-self-drawn.md must reference contracts/web-drawn/web-pal-v1.json")
            if "contracts/web-drawn/web-pal-v1.schema.json" not in doc_text:
                errors.append("docs/web-self-drawn.md must reference contracts/web-drawn/web-pal-v1.schema.json")

        host_header = repo_root / str(frozen["header_path"])
        if not host_header.is_file():
            errors.append(f"missing frozen host header: {frozen['header_path']}")
        else:
            actual_sha = hashlib.sha256(host_header.read_bytes()).hexdigest()
            if actual_sha != FROZEN_HOST_HEADER_SHA256:
                errors.append(f"frozen host ABI SHA-256 mismatch: expected {FROZEN_HOST_HEADER_SHA256}, got {actual_sha}")
        if (repo_root / "contracts" / "desktop-sdk-v1.json").is_file():
            desktop = load_json_strict(repo_root / "contracts" / "desktop-sdk-v1.json")
            if desktop.get("host_header_sha256") != FROZEN_HOST_HEADER_SHA256:
                errors.append("frozen_c_host_abi.sha256 diverges from contracts/desktop-sdk-v1.json")
        if (repo_root / "scripts" / "decpp_budget.json").is_file():
            decpp = load_json_strict(repo_root / "scripts" / "decpp_budget.json")
            decpp_sha = decpp.get("frozen_sha256", {}).get("include/kova/ffi/kova_ui_host_abi.h")  # type: ignore[union-attr]
            if decpp_sha != FROZEN_HOST_HEADER_SHA256:
                errors.append("frozen_c_host_abi.sha256 diverges from scripts/decpp_budget.json")

    # 2. Strict < 200 LOC WGSL Uber-Shader & < 32 KiB font strategy checks.
    gp = contract["graphics_pipeline"]
    assert isinstance(gp, dict)
    wgsl_lines = int(gp["wgsl_uber_shader_max_lines"])  # type: ignore[arg-type]
    if not (0 < wgsl_lines < EXCLUSIVE_MAX_WGSL_LINES):
        errors.append(
            f"graphics_pipeline.wgsl_uber_shader_max_lines ({wgsl_lines}) must be strictly < {EXCLUSIVE_MAX_WGSL_LINES}"
        )

    pfs = contract["progressive_font_strategy"]
    assert isinstance(pfs, dict)
    if int(pfs["default_first_paint_font_bytes"]) != EXPECTED_DEFAULT_FONT_BYTES:  # type: ignore[arg-type]
        errors.append("progressive_font_strategy.default_first_paint_font_bytes must be 0")
    det_subset_bytes = int(pfs["deterministic_subset_max_bytes"])  # type: ignore[arg-type]
    if not (0 < det_subset_bytes < EXCLUSIVE_MAX_SUBSET_FONT_BYTES):
        errors.append(
            f"progressive_font_strategy.deterministic_subset_max_bytes ({det_subset_bytes}) "
            f"must be strictly < {EXCLUSIVE_MAX_SUBSET_FONT_BYTES} (32 KiB)"
        )
    shards = pfs["progressive_shards"]
    assert isinstance(shards, list)
    tag0_shards = [s for s in shards if isinstance(s, dict) and s.get("tag_id") == 0]
    if len(tag0_shards) != 1:
        errors.append("progressive_font_strategy.progressive_shards must contain exactly one tag_id=0 ASCII subset shard")
    else:
        tag0_bytes = int(tag0_shards[0]["max_compressed_bytes"])  # type: ignore[arg-type]
        if not (0 < tag0_bytes < EXCLUSIVE_MAX_SUBSET_FONT_BYTES) or tag0_bytes != det_subset_bytes:
            errors.append(
                f"tag_id=0 shard max_compressed_bytes ({tag0_bytes}) must equal deterministic_subset_max_bytes "
                f"({det_subset_bytes}) and be strictly < {EXCLUSIVE_MAX_SUBSET_FONT_BYTES}"
            )

    # 3. Exact Frozen v1 Error Codes & Capability Bitmask Pin Checks.
    actual_err_map: dict[str, int] = {}
    for entry in contract["error_codes"]:  # type: ignore[union-attr]
        assert isinstance(entry, dict)
        ename = str(entry["name"])
        ecode = int(entry["code"])  # type: ignore[arg-type]
        if ename in actual_err_map:
            errors.append(f"duplicate error code name: {ename}")
        actual_err_map[ename] = ecode
    if len(contract["error_codes"]) != len(FROZEN_V1_ERROR_CODES) or actual_err_map != FROZEN_V1_ERROR_CODES:  # type: ignore[arg-type]
        errors.append(
            f"error_codes diverged from frozen v1 pin table: expected {FROZEN_V1_ERROR_CODES}, got {actual_err_map}"
        )

    actual_cap_map: dict[str, tuple[int, int, bool]] = {}
    for cap in contract["capabilities_bitmask"]:  # type: ignore[union-attr]
        assert isinstance(cap, dict)
        cname = str(cap["name"])
        bit = int(cap["bit"])  # type: ignore[arg-type]
        mask_u32 = int(cap["mask_u32"])  # type: ignore[arg-type]
        mask_hex = int(str(cap["mask_hex"]), 16)
        req_base = bool(cap["required_baseline"])
        if (1 << bit) != mask_u32 or mask_hex != mask_u32:
            errors.append(f"capability {cname} bit {bit} does not match {cap['mask_hex']} / {mask_u32}")
        if cname in actual_cap_map:
            errors.append(f"duplicate capability name: {cname}")
        actual_cap_map[cname] = (bit, mask_u32, req_base)
    if len(contract["capabilities_bitmask"]) != len(FROZEN_V1_CAPABILITIES) or actual_cap_map != FROZEN_V1_CAPABILITIES:  # type: ignore[arg-type]
        errors.append("capabilities_bitmask diverged from frozen v1 pin table")

    # 4. Exact Frozen v1 35 Wasm Imports & 12 Wasm Exports Pin Checks.
    families = contract["import_families"]
    assert isinstance(families, list)
    expected_families = {spec[0] for spec in FROZEN_V1_IMPORTS.values()}
    actual_families = {str(f["family_id"]) for f in families if isinstance(f, dict)}
    if actual_families != expected_families:
        errors.append(f"import_families mismatch: expected {sorted(expected_families)}, got {sorted(actual_families)}")

    actual_imports: dict[
        str,
        tuple[str, tuple[str, ...], tuple[str, ...], tuple[tuple[str, str, int, str], ...]],
    ] = {}
    for fam in families:
        assert isinstance(fam, dict)
        fid = str(fam["family_id"])
        if check_repo_files:
            for host_mod in fam["host_modules"]:  # type: ignore[union-attr]
                if not (repo_root / str(host_mod)).is_file():
                    errors.append(f"family {fid} references missing host module {host_mod}")
        for imp in fam["imports"]:  # type: ignore[union-attr]
            assert isinstance(imp, dict)
            imp_name = str(imp["name"])
            if imp_name in actual_imports:
                errors.append(f"duplicate kova:web_pal import name: {imp_name}")
            if imp.get("module") != "kova:web_pal":
                errors.append(f"import {imp_name} must use module 'kova:web_pal'")

            param_types_list: list[str] = []
            param_type_by_name: dict[str, str] = {}
            for p in imp["params"]:  # type: ignore[union-attr]
                assert isinstance(p, dict)
                pname = str(p["name"])
                ptype = str(p["wasm_type"])
                if pname in param_type_by_name:
                    errors.append(f"import {imp_name} duplicate param {pname}")
                if ptype not in VALID_WASM_TYPES:
                    errors.append(f"import {imp_name} invalid Wasm param type {ptype}")
                param_type_by_name[pname] = ptype
                param_types_list.append(ptype)

            result_types_tuple = tuple(str(r) for r in imp["results"])  # type: ignore[union-attr]
            for rtype in result_types_tuple:
                if rtype not in VALID_WASM_TYPES:
                    errors.append(f"import {imp_name} invalid Wasm result type {rtype}")

            slice_tuples: list[tuple[str, str, int, str]] = []
            referenced_ptrs: set[str] = set()
            for sl in imp["slices"]:  # type: ignore[union-attr]
                assert isinstance(sl, dict)
                ptr_p = str(sl["ptr_param"])
                len_p = str(sl["len_or_count_param"])
                stride = int(sl["element_stride_bytes"])  # type: ignore[arg-type]
                lifetime = str(sl["lifetime"])
                if param_type_by_name.get(ptr_p) != "i32" or param_type_by_name.get(len_p) != "i32":
                    errors.append(f"import {imp_name} slice ({ptr_p}, {len_p}) must bind i32 params")
                referenced_ptrs.add(ptr_p)
                slice_tuples.append((ptr_p, len_p, stride, lifetime))

            for pname in param_type_by_name:
                if pname.endswith("_ptr") and pname not in referenced_ptrs:
                    errors.append(f"import {imp_name} pointer param {pname!r} lacks slice contract")

            actual_imports[imp_name] = (fid, tuple(param_types_list), result_types_tuple, tuple(slice_tuples))

    missing_imports = sorted(set(FROZEN_V1_IMPORTS) - set(actual_imports))
    extra_imports = sorted(set(actual_imports) - set(FROZEN_V1_IMPORTS))
    if missing_imports:
        errors.append(f"missing frozen v1 kova:web_pal imports: {missing_imports}")
    if extra_imports:
        errors.append(f"unapproved extra kova:web_pal imports: {extra_imports}")
    for imp_name, expected_sig in FROZEN_V1_IMPORTS.items():
        if imp_name in actual_imports and actual_imports[imp_name] != expected_sig:
            errors.append(
                f"import {imp_name} signature drift: expected {expected_sig}, got {actual_imports[imp_name]}"
            )

    summary["import_count"] = len(actual_imports)

    actual_exports: dict[str, tuple[str, tuple[str, ...], tuple[str, ...]]] = {}
    for exp in contract["wasm_exports"]:  # type: ignore[union-attr]
        assert isinstance(exp, dict)
        ename = str(exp["name"])
        ekind = str(exp["kind"])
        if ename in actual_exports:
            errors.append(f"duplicate wasm export: {ename}")
        eparams = tuple(str(p["wasm_type"]) for p in exp.get("params", []))  # type: ignore[union-attr,index]
        eresults = tuple(str(r) for r in exp.get("results", []))  # type: ignore[union-attr]
        actual_exports[ename] = (ekind, eparams, eresults)

    if len(contract["wasm_exports"]) != len(FROZEN_V1_EXPORTS) or actual_exports != FROZEN_V1_EXPORTS:  # type: ignore[arg-type]
        errors.append("wasm_exports diverged from frozen v1 export pin table")

    # 5. Exact 9-Subsystem Consistency Matrix & AX Boundary Ownership Pin Checks.
    matrix = contract["consistency_matrix"]
    assert isinstance(matrix, list)
    by_subsystem: dict[str, dict[str, object]] = {}
    all_antipattern_text: list[str] = []
    for row in matrix:
        assert isinstance(row, dict)
        sid = str(row["subsystem_id"])
        if sid in by_subsystem:
            errors.append(f"duplicate consistency_matrix subsystem_id: {sid}")
        by_subsystem[sid] = row
        for anti in row["forbidden_antipatterns"]:  # type: ignore[union-attr]
            all_antipattern_text.append(str(anti))
        if check_repo_files:
            for mod_path in row["kova_modules"]:  # type: ignore[union-attr]
                if not (repo_root / str(mod_path)).is_file():
                    errors.append(f"consistency_matrix[{sid}] references missing file {mod_path}")

    if len(matrix) != len(FROZEN_V1_CONSISTENCY_MATRIX) or set(by_subsystem.keys()) != set(FROZEN_V1_CONSISTENCY_MATRIX.keys()):
        errors.append(
            f"consistency_matrix subsystems mismatch: expected {sorted(FROZEN_V1_CONSISTENCY_MATRIX)}, "
            f"got {sorted(by_subsystem)}"
        )

    for sid, (exp_name, exp_owner, exp_tier, exp_mods, exp_kova_toks, exp_host_toks) in FROZEN_V1_CONSISTENCY_MATRIX.items():
        row = by_subsystem.get(sid)
        if row is None:
            continue
        if row.get("subsystem_name") != exp_name:
            errors.append(f"subsystem {sid} name drift: expected {exp_name!r}, got {row.get('subsystem_name')!r}")
        if row.get("execution_owner") != exp_owner:
            errors.append(
                f"CONSISTENCY MATRIX VIOLATION: {sid} execution_owner must be {exp_owner!r}, "
                f"got {row.get('execution_owner')!r}"
            )
        if row.get("determinism_tier") != exp_tier:
            errors.append(
                f"subsystem {sid} determinism_tier must be {exp_tier!r}, got {row.get('determinism_tier')!r}"
            )
        actual_mods = tuple(str(m) for m in row["kova_modules"])  # type: ignore[union-attr]
        if actual_mods != exp_mods:
            errors.append(f"subsystem {sid} kova_modules drift: expected {exp_mods}, got {actual_mods}")
        kova_scope = str(row["kova_authority_scope"])
        for tok in exp_kova_toks:
            if tok not in kova_scope:
                errors.append(f"subsystem {sid} kova_authority_scope missing required boundary token {tok!r}")
        host_scope = str(row["browser_host_scope"])
        for tok in exp_host_toks:
            if tok not in host_scope:
                errors.append(f"subsystem {sid} browser_host_scope missing required boundary token {tok!r}")

    joined_anti = " | ".join(all_antipattern_text).lower()
    for needle, label in (
        ("dom-measured text layout", "DOM-measured text layout feedback loop"),
        ("virtual-dom", "JS Virtual-DOM diffing"),
        ("runtime.evaluate", "Chrome Runtime.evaluate"),
        ("harfbuzz", "static HarfBuzz in Wasm"),
        ("pointer-capturing aria overlay", "pointer-capturing ARIA overlay"),
    ):
        if needle not in joined_anti:
            errors.append(f"consistency_matrix forbidden_antipatterns must explicitly ban {label}")

    # 6. Independent Sub-Budget Hard Caps, Mandatory Profiles & Live Gzip Checks.
    budget = contract["first_paint_budget"]
    assert isinstance(budget, dict)
    total_cap = int(budget["total_compressed_cap_bytes"])  # type: ignore[arg-type]
    if total_cap > MAX_TOTAL_BYTES:
        errors.append(f"total_compressed_cap_bytes {total_cap} exceeds 550 KiB ({MAX_TOTAL_BYTES})")
    if int(budget["total_compressed_cap_kib"]) * 1024 != total_cap:  # type: ignore[arg-type]
        errors.append("total_compressed_cap_kib * 1024 must equal total_compressed_cap_bytes")
    if not (0 < int(budget["cold_first_frame_cap_ms"]) < EXCLUSIVE_MAX_SLOW_4G_MS):  # type: ignore[arg-type]
        errors.append(f"cold_first_frame_cap_ms must be strictly < {EXCLUSIVE_MAX_SLOW_4G_MS}")

    components = budget["byte_components"]
    assert isinstance(components, list)
    comp_map: dict[str, dict[str, object]] = {}
    sum_max_bytes = 0
    sum_default_bytes = 0
    for comp in components:
        assert isinstance(comp, dict)
        cid = str(comp["component_id"])
        if cid in comp_map:
            errors.append(f"duplicate byte budget component: {cid}")
        comp_map[cid] = comp
        c_max = int(comp["max_compressed_bytes"])  # type: ignore[arg-type]
        c_def = int(comp["default_mode_bytes"])  # type: ignore[arg-type]
        if c_def > c_max:
            errors.append(f"component {cid} default_mode_bytes ({c_def}) > max_compressed_bytes ({c_max})")
        hard_cap = FROZEN_BYTE_COMPONENT_CAPS.get(cid)
        if hard_cap is None:
            errors.append(f"unknown byte budget component: {cid}")
        elif c_max > hard_cap:
            errors.append(f"component {cid} max_compressed_bytes ({c_max}) exceeds frozen sub-cap ({hard_cap})")
        sum_max_bytes += c_max
        sum_default_bytes += c_def

    if set(comp_map.keys()) != set(FROZEN_BYTE_COMPONENT_CAPS.keys()):
        errors.append(
            f"byte_components mismatch: expected {sorted(FROZEN_BYTE_COMPONENT_CAPS)}, got {sorted(comp_map)}"
        )

    wasm_bytes = int(comp_map.get("pure_kova_core_and_ui_wasm", {}).get("max_compressed_bytes", 0))  # type: ignore[arg-type]
    html_wgsl_bytes = int(comp_map.get("html_boot_shell_and_wgsl_uber_shader", {}).get("max_compressed_bytes", 0))  # type: ignore[arg-type]
    js_loader_cap = int(comp_map.get("web_pal_js_host_loader", {}).get("max_compressed_bytes", 0))  # type: ignore[arg-type]
    font_comp = comp_map.get("initial_latin_subset_font_and_metrics", {})
    font_max_bytes = int(font_comp.get("max_compressed_bytes", 0))  # type: ignore[arg-type]
    font_def_bytes = int(font_comp.get("default_mode_bytes", -1))  # type: ignore[arg-type]

    if wasm_bytes > MAX_WASM_BYTES:
        errors.append(f"Wasm component ({wasm_bytes} B) exceeds frozen 450 KiB cap ({MAX_WASM_BYTES} B)")
    if html_wgsl_bytes + js_loader_cap > MAX_GLUE_COMBINED_BYTES:
        errors.append(
            f"Combined HTML+WGSL+JS glue ({html_wgsl_bytes + js_loader_cap} B) "
            f"exceeds frozen 35 KiB cap ({MAX_GLUE_COMBINED_BYTES} B)"
        )
    if font_def_bytes != EXPECTED_DEFAULT_FONT_BYTES:
        errors.append(f"default HostSystemFont first-paint bytes ({font_def_bytes}) must be 0")
    if not (0 < font_max_bytes < EXCLUSIVE_MAX_SUBSET_FONT_BYTES) or font_max_bytes != det_subset_bytes:
        errors.append(
            f"initial_latin_subset_font_and_metrics ({font_max_bytes} B) must equal "
            f"deterministic_subset_max_bytes ({det_subset_bytes} B) and be strictly < {EXCLUSIVE_MAX_SUBSET_FONT_BYTES} B"
        )
    if sum_max_bytes > MAX_TOTAL_BYTES or sum_max_bytes != total_cap:
        errors.append(
            f"byte_components sum ({sum_max_bytes} B) must equal total_compressed_cap_bytes ({total_cap} B) "
            f"and be <= {MAX_TOTAL_BYTES} B"
        )
    if sum_default_bytes != int(budget["default_mode_active_transfer_cap_bytes"]):  # type: ignore[arg-type]
        errors.append(
            f"default_mode_active_transfer_cap_bytes ({budget['default_mode_active_transfer_cap_bytes']}) "
            f"!= sum of default_mode_bytes ({sum_default_bytes})"
        )

    summary["byte_budget_sum"] = sum_max_bytes
    summary["default_mode_byte_sum"] = sum_default_bytes
    summary["js_loader_cap_bytes"] = js_loader_cap

    if check_repo_files:
        shipped_runtime_files = sorted(
            p for p in (repo_root / "web" / "runtime").glob("*.mjs") if not p.name.endswith(".src.mjs")
        )
        all_web_runtime_glob = sorted((repo_root / "web" / "runtime").glob("*.mjs"))
        if not shipped_runtime_files:
            errors.append("no shipped web/runtime/*.mjs files found")

        measured_listed_gzip = 0
        for rel in budget["js_runtime_measured_files"]:  # type: ignore[union-attr]
            fp = repo_root / str(rel)
            if not fp.is_file():
                errors.append(f"missing measured JS runtime file: {rel}")
                continue
            measured_listed_gzip += gzip_size_deterministic(fp.read_bytes())

        shipped_dir_gzip = sum(gzip_size_deterministic(p.read_bytes()) for p in shipped_runtime_files)
        all_glob_gzip = sum(gzip_size_deterministic(p.read_bytes()) for p in all_web_runtime_glob)
        effective_js_cap = min(js_loader_cap, MAX_JS_LOADER_BYTES)

        for actual_gz, label in (
            (measured_listed_gzip, "measured JS host runtime + transfer"),
            (shipped_dir_gzip, "shipped web/runtime/*.mjs"),
            (all_glob_gzip, "all web/runtime/*.mjs"),
        ):
            if actual_gz > effective_js_cap:
                errors.append(f"{label} gzip sum ({actual_gz} B) exceeds JS loader cap ({effective_js_cap} B)")

        summary["measured_js_plus_transfer_gzip"] = measured_listed_gzip
        summary["shipped_web_runtime_gzip"] = shipped_dir_gzip
        summary["all_web_runtime_glob_gzip"] = all_glob_gzip

    # Mandatory latency profiles check: BOTH slow_4g_cold_gate AND broadband_fast_4g_cold_target required.
    profiles = budget["target_profiles"]
    assert isinstance(profiles, list)
    profile_map: dict[str, dict[str, object]] = {}
    phase_sums: dict[str, int] = {}
    for prof in profiles:
        assert isinstance(prof, dict)
        pid = str(prof["profile_id"])
        if pid in profile_map:
            errors.append(f"duplicate latency profile_id: {pid}")
        profile_map[pid] = prof
        phases = prof["phases"]
        assert isinstance(phases, dict)
        if set(phases.keys()) != set(REQUIRED_LATENCY_PHASES):
            errors.append(f"profile {pid} phases mismatch: {sorted(phases.keys())}")
        total_ms = sum(int(phases[k]) for k in REQUIRED_LATENCY_PHASES if k in phases)
        phase_sums[pid] = total_ms
        cap_ms = int(prof["total_cap_ms"])  # type: ignore[arg-type]
        if total_ms > cap_ms:
            errors.append(f"profile {pid} phase sum ({total_ms} ms) exceeds profile total_cap_ms ({cap_ms} ms)")

    required_profiles = {"slow_4g_cold_gate", "broadband_fast_4g_cold_target"}
    if len(profiles) != 2 or set(profile_map.keys()) != required_profiles:
        errors.append(
            f"target_profiles must include exact mandatory profiles {sorted(required_profiles)}, "
            f"got {sorted(profile_map.keys())}"
        )

    if "slow_4g_cold_gate" in profile_map:
        slow_prof = profile_map["slow_4g_cold_gate"]
        slow_cap = int(slow_prof["total_cap_ms"])  # type: ignore[arg-type]
        slow_sum = phase_sums["slow_4g_cold_gate"]
        if slow_prof.get("is_hard_ci_gate") is not True:
            errors.append("slow_4g_cold_gate must set is_hard_ci_gate=true")
        if slow_cap >= EXCLUSIVE_MAX_SLOW_4G_MS or slow_sum >= EXCLUSIVE_MAX_SLOW_4G_MS:
            errors.append(
                f"slow_4g_cold_gate cap ({slow_cap} ms) and phase sum ({slow_sum} ms) "
                f"must both be strictly < {EXCLUSIVE_MAX_SLOW_4G_MS} ms"
            )

    if "broadband_fast_4g_cold_target" in profile_map:
        bb_prof = profile_map["broadband_fast_4g_cold_target"]
        bb_cap = int(bb_prof["total_cap_ms"])  # type: ignore[arg-type]
        bb_sum = phase_sums["broadband_fast_4g_cold_target"]
        if bb_cap > MAX_BROADBAND_MS or bb_sum > MAX_BROADBAND_MS:
            errors.append(
                f"broadband_fast_4g_cold_target cap ({bb_cap} ms) and phase sum ({bb_sum} ms) "
                f"must both be <= {MAX_BROADBAND_MS} ms"
            )

    summary["latency_phase_sums_ms"] = phase_sums
    return errors, summary


def run_negative_self_tests(base_contract: dict[str, object], schema: dict[str, object], repo_root: Path) -> tuple[list[str], int]:
    failures: list[str] = []
    executed = 0

    def expect_fail(label: str, mutator) -> None:
        nonlocal executed
        executed += 1
        candidate = copy.deepcopy(base_contract)
        mutator(candidate)
        errs_with_schema, _ = validate_contract_semantics(candidate, schema, repo_root, check_repo_files=False)
        if not errs_with_schema:
            failures.append(f"self-test {label!r} unexpectedly passed schema+semantic validation")
        # Also verify independent semantic pin tables reject the mutation even with an empty schema {}!
        errs_pin_only, _ = validate_contract_semantics(candidate, {"type": "object"}, repo_root, check_repo_files=False)
        if not errs_pin_only:
            failures.append(f"self-test {label!r} unexpectedly bypassed schema-independent semantic pin checks")

    # BLOCK 2 negative tests: ABI deletion, return type tamper, error code swap, capability swap, export drift
    def _delete_surface_destroy(c: dict[str, object]) -> None:
        surf = next(f for f in c["import_families"] if f["family_id"] == "surface")  # type: ignore[union-attr,index]
        surf["imports"] = [i for i in surf["imports"] if i["name"] != "web_pal_surface_destroy"]

    def _monotonic_ns_return_i32(c: dict[str, object]) -> None:
        clk = next(f for f in c["import_families"] if f["family_id"] == "clock_vsync")  # type: ignore[union-attr,index]
        imp = next(i for i in clk["imports"] if i["name"] == "web_pal_monotonic_ns")
        imp["results"] = ["i32"]

    def _swap_ok_and_pending_error_codes(c: dict[str, object]) -> None:
        ok_entry = next(e for e in c["error_codes"] if e["name"] == "WEB_PAL_OK")  # type: ignore[union-attr,index]
        pending_entry = next(e for e in c["error_codes"] if e["name"] == "WEB_PAL_PENDING")  # type: ignore[union-attr,index]
        ok_entry["code"], pending_entry["code"] = pending_entry["code"], ok_entry["code"]

    def _swap_capability_bits(c: dict[str, object]) -> None:
        c0, c1 = c["capabilities_bitmask"][0], c["capabilities_bitmask"][1]  # type: ignore[index]
        c0["name"], c1["name"] = c1["name"], c0["name"]

    expect_fail("delete_web_pal_surface_destroy", _delete_surface_destroy)
    expect_fail("web_pal_monotonic_ns_return_i32", _monotonic_ns_return_i32)
    expect_fail("swap_ok_and_pending_error_codes", _swap_ok_and_pending_error_codes)
    expect_fail("swap_capability_bit_names", _swap_capability_bits)

    # BLOCK 3 negative tests: Wasm 451 KiB (total invariant), Glue 36 KiB (total invariant),
    # Broadband 2000 ms, Delete Slow 4G profile, Tamper ANY of the 9 subsystems (including AX owner & AX boundary)
    def _shift_1kib_headroom_to_wasm_451kib(c: dict[str, object]) -> None:
        comps = {x["component_id"]: x for x in c["first_paint_budget"]["byte_components"]}  # type: ignore[index]
        comps["pure_kova_core_and_ui_wasm"]["max_compressed_bytes"] += 1024
        comps["headroom"]["max_compressed_bytes"] -= 1024

    def _shift_1kib_headroom_to_glue_36kib(c: dict[str, object]) -> None:
        comps = {x["component_id"]: x for x in c["first_paint_budget"]["byte_components"]}  # type: ignore[index]
        comps["web_pal_js_host_loader"]["max_compressed_bytes"] += 1024
        comps["headroom"]["max_compressed_bytes"] -= 1024

    def _broadband_cap_and_phases_2000ms(c: dict[str, object]) -> None:
        bb = next(
            p for p in c["first_paint_budget"]["target_profiles"]  # type: ignore[index]
            if p["profile_id"] == "broadband_fast_4g_cold_target"
        )
        bb["total_cap_ms"] = 2000
        bb["phases"]["fetch"] = 1490  # 1490 + 280 + 80 + 90 + 60 == 2000 ms

    def _delete_slow_4g_profile(c: dict[str, object]) -> None:
        c["first_paint_budget"]["target_profiles"] = [  # type: ignore[index]
            p for p in c["first_paint_budget"]["target_profiles"]  # type: ignore[index]
            if p["profile_id"] != "slow_4g_cold_gate"
        ]

    def _tamper_ax_semantic_boundary(c: dict[str, object]) -> None:
        ax = next(r for r in c["consistency_matrix"] if r["subsystem_id"] == "accessibility_virtual_ax")  # type: ignore[union-attr,index]
        ax["kova_authority_scope"] = "Browser DOM owns semantic tree generation directly."

    expect_fail("total_unchanged_wasm_451_kib", _shift_1kib_headroom_to_wasm_451kib)
    expect_fail("total_unchanged_glue_36_kib", _shift_1kib_headroom_to_glue_36kib)
    expect_fail("broadband_cap_and_sum_2000_ms", _broadband_cap_and_phases_2000ms)
    expect_fail("delete_slow_4g_profile", _delete_slow_4g_profile)
    expect_fail("tamper_virtual_ax_semantic_boundary", _tamper_ax_semantic_boundary)

    # Flip execution_owner on ALL 9 consistency-matrix subsystems (including Accessibility / VirtualAX)
    for sid, (_, pinned_owner, _, _, _, _) in FROZEN_V1_CONSISTENCY_MATRIX.items():
        flipped = "pure_kova_wasm" if pinned_owner == "browser_host_pal" else "browser_host_pal"
        expect_fail(
            f"flip_owner_{sid}",
            lambda c, s=sid, fl=flipped: next(
                r for r in c["consistency_matrix"] if r["subsystem_id"] == s  # type: ignore[union-attr,index]
            ).__setitem__("execution_owner", fl),
        )

    # BLOCK 4 strict less-than (<) boundary negative tests: wgsl=200, subset_font=32768, slow_4g=5000
    expect_fail(
        "wgsl_loc_boundary_200",
        lambda c: c["graphics_pipeline"].__setitem__("wgsl_uber_shader_max_lines", 200),  # type: ignore[index]
    )

    def _subset_font_boundary_32768(c: dict[str, object]) -> None:
        c["progressive_font_strategy"]["deterministic_subset_max_bytes"] = 32768  # type: ignore[index]
        c["progressive_font_strategy"]["progressive_shards"][0]["max_compressed_bytes"] = 32768  # type: ignore[index]
        comps = {x["component_id"]: x for x in c["first_paint_budget"]["byte_components"]}  # type: ignore[index]
        comps["initial_latin_subset_font_and_metrics"]["max_compressed_bytes"] = 32768
        comps["headroom"]["max_compressed_bytes"] = 33792

    def _slow_4g_boundary_5000(c: dict[str, object]) -> None:
        c["first_paint_budget"]["cold_first_frame_cap_ms"] = 5000  # type: ignore[index]
        s4g = next(
            p for p in c["first_paint_budget"]["target_profiles"]  # type: ignore[index]
            if p["profile_id"] == "slow_4g_cold_gate"
        )
        s4g["total_cap_ms"] = 5000
        s4g["phases"]["fetch"] = 3700  # 3700 + 650 + 250 + 220 + 180 == 5000 ms

    def _slow_4g_cap_boundary_5000(c: dict[str, object]) -> None:
        s4g = next(
            p for p in c["first_paint_budget"]["target_profiles"]  # type: ignore[index]
            if p["profile_id"] == "slow_4g_cold_gate"
        )
        s4g["total_cap_ms"] = 5000

    expect_fail("subset_font_boundary_32768", _subset_font_boundary_32768)
    expect_fail("slow_4g_phase_sum_boundary_5000", _slow_4g_boundary_5000)
    expect_fail("slow_4g_cap_boundary_5000", _slow_4g_cap_boundary_5000)

    expect_fail(
        "invalid_wasm_externref_param",
        lambda c: c["import_families"][0]["imports"][1]["params"][0].__setitem__("wasm_type", "externref"),  # type: ignore[index]
    )
    expect_fail(
        "byte_budget_over_550_kib",
        lambda c: c["first_paint_budget"]["byte_components"][-1].__setitem__("max_compressed_bytes", 40000),  # type: ignore[index]
    )
    expect_fail(
        "unexpected_top_level_property",
        lambda c: c.__setitem__("unapproved_escape_hatch", True),
    )

    return failures, executed


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate kova:web_pal v1 contract, frozen ABI pins, and budgets.")
    parser.add_argument("--repo-root", type=Path, default=ROOT)
    parser.add_argument("--schema", type=Path, default=DEFAULT_SCHEMA)
    parser.add_argument("--contract", type=Path, default=DEFAULT_CONTRACT)
    parser.add_argument("--strict", action="store_true", help="Run full repo verification and negative self-tests.")
    args = parser.parse_args()

    repo_root = args.repo_root.resolve()
    schema = load_json_strict(args.schema.resolve())
    contract = load_json_strict(args.contract.resolve())

    errors, summary = validate_contract_semantics(contract, schema, repo_root, check_repo_files=True)
    neg_failures, neg_count = run_negative_self_tests(contract, schema, repo_root)
    errors.extend(neg_failures)

    if errors:
        for err in errors:
            print(f"[web-pal-gate] ERROR: {err}", file=sys.stderr)
        return 1

    print(
        f"[web-pal-gate] contract={contract['id']} namespace={contract['import_namespace']} "
        f"abi=v{contract['abi_version']} imports={summary['import_count']}"
    )
    print(
        f"  byte_budget_cap       : {summary['byte_budget_sum']:6d} / {MAX_TOTAL_BYTES:6d} B "
        f"(wasm<={MAX_WASM_BYTES} B, glue<={MAX_GLUE_COMBINED_BYTES} B, "
        f"subset_font<{EXCLUSIVE_MAX_SUBSET_FONT_BYTES} B, default_active={summary['default_mode_byte_sum']} B) [OK]"
    )
    print(
        f"  js_loader_gzip_actual : {summary['measured_js_plus_transfer_gzip']:6d} / "
        f"{summary['js_loader_cap_bytes']:6d} B "
        f"(web/runtime shipped={summary['shipped_web_runtime_gzip']} B, "
        f"all *.mjs={summary['all_web_runtime_glob_gzip']} B) [OK]"
    )
    for pid, ms in summary["latency_phase_sums_ms"].items():  # type: ignore[union-attr]
        cap_str = f"<{EXCLUSIVE_MAX_SLOW_4G_MS}" if pid == "slow_4g_cold_gate" else f"<={MAX_BROADBAND_MS}"
        print(f"  latency_{pid:28s}: {ms:4d} / {cap_str} ms [OK]")
    print(
        f"[web-pal-gate] PASS (schema + {summary['import_count']} pinned Wasm signatures + "
        f"{len(FROZEN_V1_CONSISTENCY_MATRIX)}-row pinned matrix + {neg_count} dual-layer negative self-tests)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())

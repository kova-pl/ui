#!/usr/bin/env python3
"""Validate frozen kova:web_pal v1 schema, ABI signatures, red-line matrix, and <=550KB/<5s budget (KOV-1612)."""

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
DEFAULT_SCHEMA = ROOT / "contracts" / "web-pal-v1.schema.json"
DEFAULT_CONTRACT = ROOT / "contracts" / "web-pal-v1.json"

VALID_WASM_TYPES = {"i32", "i64", "f32", "f64"}
MAX_TOTAL_BYTES = 550 * 1024  # 563,200 bytes (550 KiB)
MAX_COLD_FIRST_FRAME_MS = 5000

REQUIRED_FAMILIES = {
    "surface",
    "clock_vsync",
    "input_ime_transfer",
    "font_text",
    "virtual_ax",
}

REQUIRED_PURE_KOVA_SUBSYSTEMS = {
    "reactive_graph_and_controller",
    "flex_grid_layout",
    "uax_and_text_layout",
    "display_list_rendertape_and_damage",
    "scroll_domain",
}

REQUIRED_ALL_SUBSYSTEMS = REQUIRED_PURE_KOVA_SUBSYSTEMS | {
    "ime_composition",
    "clipboard_transfer",
    "accessibility_virtual_ax",
    "gpu_raster_backend",
}

REQUIRED_LATENCY_PHASES = (
    "fetch",
    "wasm_compile_instantiate",
    "font_bootstrap",
    "first_layout_and_tape",
    "first_gpu_present",
)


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
    if errors:
        return errors, summary

    # 1. Verify namespace, ABI version, and frozen C11 host header SHA-256 parity.
    if contract.get("import_namespace") != "kova:web_pal":
        errors.append("import_namespace must be 'kova:web_pal'")
    if contract.get("abi_version") != 1:
        errors.append("abi_version must be 1")

    frozen = contract["frozen_c_host_abi"]
    assert isinstance(frozen, dict)
    if check_repo_files:
        host_header = repo_root / str(frozen["header_path"])
        if not host_header.is_file():
            errors.append(f"missing frozen host header: {frozen['header_path']}")
        else:
            actual_sha = hashlib.sha256(host_header.read_bytes()).hexdigest()
            if actual_sha != frozen["sha256"]:
                errors.append(f"frozen host ABI SHA-256 mismatch: expected {frozen['sha256']}, got {actual_sha}")
        if (repo_root / "contracts" / "desktop-sdk-v1.json").is_file():
            desktop = load_json_strict(repo_root / "contracts" / "desktop-sdk-v1.json")
            if desktop.get("host_header_sha256") != frozen["sha256"]:
                errors.append("frozen_c_host_abi.sha256 diverges from contracts/desktop-sdk-v1.json")
        if (repo_root / "scripts" / "decpp_budget.json").is_file():
            decpp = load_json_strict(repo_root / "scripts" / "decpp_budget.json")
            decpp_sha = decpp.get("frozen_sha256", {}).get("include/kova/ffi/kova_ui_host_abi.h")  # type: ignore[union-attr]
            if decpp_sha != frozen["sha256"]:
                errors.append("frozen_c_host_abi.sha256 diverges from scripts/decpp_budget.json")

    # 2. Verify error codes & capability bitmask uniqueness and bit math.
    seen_err_names: set[str] = set()
    seen_err_codes: set[int] = set()
    for entry in contract["error_codes"]:  # type: ignore[union-attr]
        assert isinstance(entry, dict)
        name = str(entry["name"])
        code = int(entry["code"])  # type: ignore[arg-type]
        if name in seen_err_names or code in seen_err_codes:
            errors.append(f"duplicate error code or symbol: {name}={code}")
        seen_err_names.add(name)
        seen_err_codes.add(code)
    if 0 not in seen_err_codes or -1 not in seen_err_codes:
        errors.append("error_codes must define 0 (WEB_PAL_OK) and -1 (WEB_PAL_PENDING)")

    seen_cap_bits: set[int] = set()
    seen_cap_names: set[str] = set()
    for cap in contract["capabilities_bitmask"]:  # type: ignore[union-attr]
        assert isinstance(cap, dict)
        name = str(cap["name"])
        bit = int(cap["bit"])  # type: ignore[arg-type]
        mask_u32 = int(cap["mask_u32"])  # type: ignore[arg-type]
        mask_hex = int(str(cap["mask_hex"]), 16)
        if (1 << bit) != mask_u32 or mask_hex != mask_u32:
            errors.append(f"capability {name} bit {bit} does not match mask {cap['mask_hex']} / {mask_u32}")
        if bit in seen_cap_bits or name in seen_cap_names:
            errors.append(f"duplicate capability bit or name: {name} (bit {bit})")
        seen_cap_bits.add(bit)
        seen_cap_names.add(name)

    # 3. Verify all 5 host import families, Wasm signatures, and slice lifetimes.
    families = contract["import_families"]
    assert isinstance(families, list)
    family_ids = {str(f["family_id"]) for f in families if isinstance(f, dict)}
    if family_ids != REQUIRED_FAMILIES:
        errors.append(f"import_families mismatch: expected {sorted(REQUIRED_FAMILIES)}, got {sorted(family_ids)}")

    seen_imports: set[str] = set()
    total_imports = 0
    for fam in families:
        assert isinstance(fam, dict)
        if check_repo_files:
            for host_mod in fam["host_modules"]:  # type: ignore[union-attr]
                if not (repo_root / str(host_mod)).is_file():
                    errors.append(f"family {fam['family_id']} references missing host module {host_mod}")
        for imp in fam["imports"]:  # type: ignore[union-attr]
            assert isinstance(imp, dict)
            total_imports += 1
            imp_name = str(imp["name"])
            if imp_name in seen_imports:
                errors.append(f"duplicate kova:web_pal import name: {imp_name}")
            seen_imports.add(imp_name)
            if imp.get("module") != "kova:web_pal":
                errors.append(f"import {imp_name} must use module 'kova:web_pal'")

            param_types: dict[str, str] = {}
            for p in imp["params"]:  # type: ignore[union-attr]
                assert isinstance(p, dict)
                pname = str(p["name"])
                ptype = str(p["wasm_type"])
                if pname in param_types:
                    errors.append(f"import {imp_name} has duplicate parameter {pname}")
                if ptype not in VALID_WASM_TYPES:
                    errors.append(f"import {imp_name} param {pname} has invalid Wasm type {ptype}")
                param_types[pname] = ptype

            for rtype in imp["results"]:  # type: ignore[union-attr]
                if str(rtype) not in VALID_WASM_TYPES:
                    errors.append(f"import {imp_name} has invalid result Wasm type {rtype}")

            # Every slice must reference valid i32 ptr and i32 len/count parameters.
            referenced_ptr_params: set[str] = set()
            for sl in imp["slices"]:  # type: ignore[union-attr]
                assert isinstance(sl, dict)
                ptr_p = str(sl["ptr_param"])
                len_p = str(sl["len_or_count_param"])
                if param_types.get(ptr_p) != "i32":
                    errors.append(f"import {imp_name} slice ptr_param {ptr_p!r} must be an i32 parameter")
                if param_types.get(len_p) != "i32":
                    errors.append(f"import {imp_name} slice len_or_count_param {len_p!r} must be an i32 parameter")
                referenced_ptr_params.add(ptr_p)

            for pname in param_types:
                if pname.endswith("_ptr") and pname not in referenced_ptr_params:
                    errors.append(f"import {imp_name} pointer param {pname!r} lacks a slice lifetime contract")

    summary["import_count"] = total_imports

    # 4. Verify Wasm exports.
    seen_exports: set[str] = set()
    for exp in contract["wasm_exports"]:  # type: ignore[union-attr]
        assert isinstance(exp, dict)
        ename = str(exp["name"])
        if ename in seen_exports:
            errors.append(f"duplicate wasm export: {ename}")
        seen_exports.add(ename)
        if exp["kind"] == "function":
            for p in exp.get("params", []):  # type: ignore[union-attr]
                if p["wasm_type"] not in VALID_WASM_TYPES:  # type: ignore[index]
                    errors.append(f"export {ename} invalid param type {p['wasm_type']}")  # type: ignore[index]
            for r in exp.get("results", []):  # type: ignore[union-attr]
                if r not in VALID_WASM_TYPES:
                    errors.append(f"export {ename} invalid result type {r}")
    if "memory" not in seen_exports:
        errors.append("wasm_exports must include linear 'memory'")

    # 5. Verify Cross-Platform Consistency Matrix & Red-Line Invariants.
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

    if set(by_subsystem.keys()) != REQUIRED_ALL_SUBSYSTEMS:
        errors.append(
            f"consistency_matrix subsystems mismatch: expected {sorted(REQUIRED_ALL_SUBSYSTEMS)}, "
            f"got {sorted(by_subsystem.keys())}"
        )

    for must_kova in sorted(REQUIRED_PURE_KOVA_SUBSYSTEMS):
        row = by_subsystem.get(must_kova)
        if row is not None and row.get("execution_owner") != "pure_kova_wasm":
            errors.append(
                f"RED-LINE VIOLATION: subsystem {must_kova!r} MUST be owned by 'pure_kova_wasm', "
                f"got {row.get('execution_owner')!r}"
            )

    joined_anti = " | ".join(all_antipattern_text).lower()
    for needle, label in (
        ("dom-measured text layout", "DOM-measured text layout feedback loop"),
        ("virtual-dom", "JS Virtual-DOM diffing"),
        ("runtime.evaluate", "Chrome Runtime.evaluate"),
        ("harfbuzz", "static HarfBuzz in Wasm"),
    ):
        if needle not in joined_anti:
            errors.append(f"consistency_matrix forbidden_antipatterns must explicitly ban {label}")

    # 6. Verify First-Paint Byte & Cold Latency Budgets + Live JS Runtime Gzip Sizes.
    budget = contract["first_paint_budget"]
    assert isinstance(budget, dict)
    total_cap = int(budget["total_compressed_cap_bytes"])  # type: ignore[arg-type]
    if total_cap > MAX_TOTAL_BYTES:
        errors.append(f"total_compressed_cap_bytes {total_cap} exceeds 550 KiB ({MAX_TOTAL_BYTES})")
    if int(budget["total_compressed_cap_kib"]) * 1024 != total_cap:  # type: ignore[arg-type]
        errors.append("total_compressed_cap_kib * 1024 must equal total_compressed_cap_bytes")

    components = budget["byte_components"]
    assert isinstance(components, list)
    seen_comp_ids: set[str] = set()
    sum_max_bytes = 0
    sum_default_bytes = 0
    js_loader_cap = 0
    for comp in components:
        assert isinstance(comp, dict)
        cid = str(comp["component_id"])
        if cid in seen_comp_ids:
            errors.append(f"duplicate byte budget component: {cid}")
        seen_comp_ids.add(cid)
        c_max = int(comp["max_compressed_bytes"])  # type: ignore[arg-type]
        c_def = int(comp["default_mode_bytes"])  # type: ignore[arg-type]
        if c_def > c_max:
            errors.append(f"component {cid} default_mode_bytes ({c_def}) > max_compressed_bytes ({c_max})")
        sum_max_bytes += c_max
        sum_default_bytes += c_def
        if cid == "web_pal_js_host_loader":
            js_loader_cap = c_max

    if sum_max_bytes > MAX_TOTAL_BYTES or sum_max_bytes > total_cap:
        errors.append(f"byte_components sum {sum_max_bytes} exceeds cap {min(total_cap, MAX_TOTAL_BYTES)}")
    if sum_default_bytes != int(budget["default_mode_active_transfer_cap_bytes"]):  # type: ignore[arg-type]
        errors.append(
            f"default_mode_active_transfer_cap_bytes ({budget['default_mode_active_transfer_cap_bytes']}) "
            f"!= sum of default_mode_bytes ({sum_default_bytes})"
        )
    if js_loader_cap <= 0:
        errors.append("missing web_pal_js_host_loader component cap")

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
        per_file_gzip: dict[str, int] = {}
        for rel in budget["js_runtime_measured_files"]:  # type: ignore[union-attr]
            fp = repo_root / str(rel)
            if not fp.is_file():
                errors.append(f"missing measured JS runtime file: {rel}")
                continue
            gz = gzip_size_deterministic(fp.read_bytes())
            per_file_gzip[str(rel)] = gz
            measured_listed_gzip += gz

        shipped_dir_gzip = sum(gzip_size_deterministic(p.read_bytes()) for p in shipped_runtime_files)
        all_glob_gzip = sum(gzip_size_deterministic(p.read_bytes()) for p in all_web_runtime_glob)

        if measured_listed_gzip > js_loader_cap:
            errors.append(
                f"measured JS host runtime + transfer gzip sum ({measured_listed_gzip} B) "
                f"exceeds web_pal_js_host_loader cap ({js_loader_cap} B)"
            )
        if shipped_dir_gzip > js_loader_cap:
            errors.append(
                f"shipped web/runtime/*.mjs gzip sum ({shipped_dir_gzip} B) "
                f"exceeds web_pal_js_host_loader cap ({js_loader_cap} B)"
            )
        if all_glob_gzip > js_loader_cap:
            errors.append(
                f"all web/runtime/*.mjs (including .src.mjs) gzip sum ({all_glob_gzip} B) "
                f"exceeds web_pal_js_host_loader cap ({js_loader_cap} B)"
            )

        summary["per_file_gzip"] = per_file_gzip
        summary["measured_js_plus_transfer_gzip"] = measured_listed_gzip
        summary["shipped_web_runtime_gzip"] = shipped_dir_gzip
        summary["all_web_runtime_glob_gzip"] = all_glob_gzip

    # Latency profiles check.
    profiles = budget["target_profiles"]
    assert isinstance(profiles, list)
    hard_gate_count = 0
    phase_sums: dict[str, int] = {}
    for prof in profiles:
        assert isinstance(prof, dict)
        pid = str(prof["profile_id"])
        cap_ms = int(prof["total_cap_ms"])  # type: ignore[arg-type]
        phases = prof["phases"]
        assert isinstance(phases, dict)
        if tuple(phases.keys()) != REQUIRED_LATENCY_PHASES and set(phases.keys()) != set(REQUIRED_LATENCY_PHASES):
            errors.append(f"profile {pid} phases mismatch: {sorted(phases.keys())}")
        total_ms = sum(int(phases[k]) for k in REQUIRED_LATENCY_PHASES if k in phases)
        phase_sums[pid] = total_ms
        if total_ms >= MAX_COLD_FIRST_FRAME_MS:
            errors.append(f"profile {pid} phase sum {total_ms} ms must be strictly < {MAX_COLD_FIRST_FRAME_MS} ms")
        if total_ms >= cap_ms and prof.get("is_hard_ci_gate"):
            errors.append(f"hard CI gate profile {pid} phase sum {total_ms} ms must be strictly < {cap_ms} ms")
        elif total_ms > cap_ms:
            errors.append(f"profile {pid} phase sum {total_ms} ms exceeds profile cap {cap_ms} ms")
        if prof.get("is_hard_ci_gate"):
            hard_gate_count += 1

    if hard_gate_count < 1:
        errors.append("target_profiles must include at least one is_hard_ci_gate=true profile")
    summary["latency_phase_sums_ms"] = phase_sums

    return errors, summary


def run_negative_self_tests(base_contract: dict[str, object], schema: dict[str, object], repo_root: Path) -> list[str]:
    failures: list[str] = []

    def expect_fail(label: str, mutator) -> None:
        candidate = copy.deepcopy(base_contract)
        mutator(candidate)
        errs, _ = validate_contract_semantics(candidate, schema, repo_root, check_repo_files=False)
        if not errs:
            failures.append(f"self-test {label!r} unexpectedly passed validation")

    expect_fail(
        "layout_delegated_to_browser_dom",
        lambda c: next(r for r in c["consistency_matrix"] if r["subsystem_id"] == "flex_grid_layout").__setitem__(
            "execution_owner", "browser_host_pal"
        ),
    )
    expect_fail(
        "shaper_delegated_to_browser_dom",
        lambda c: next(r for r in c["consistency_matrix"] if r["subsystem_id"] == "uax_and_text_layout").__setitem__(
            "execution_owner", "browser_host_pal"
        ),
    )
    expect_fail(
        "rendertape_delegated_to_browser_dom",
        lambda c: next(
            r for r in c["consistency_matrix"] if r["subsystem_id"] == "display_list_rendertape_and_damage"
        ).__setitem__("execution_owner", "browser_host_pal"),
    )
    expect_fail(
        "reactive_graph_delegated_to_browser_dom",
        lambda c: next(
            r for r in c["consistency_matrix"] if r["subsystem_id"] == "reactive_graph_and_controller"
        ).__setitem__("execution_owner", "browser_host_pal"),
    )
    expect_fail(
        "invalid_wasm_externref_param",
        lambda c: c["import_families"][0]["imports"][1]["params"][0].__setitem__("wasm_type", "externref"),
    )
    expect_fail(
        "byte_budget_over_550_kib",
        lambda c: c["first_paint_budget"]["byte_components"][-1].__setitem__("max_compressed_bytes", 40000),
    )
    expect_fail(
        "cold_tti_reaches_5000_ms",
        lambda c: c["first_paint_budget"]["target_profiles"][0]["phases"].__setitem__("fetch", 3700),
    )
    expect_fail(
        "unexpected_top_level_property",
        lambda c: c.__setitem__("unapproved_escape_hatch", True),
    )
    return failures


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate kova:web_pal v1 contract, red-line matrix, and budgets.")
    parser.add_argument("--repo-root", type=Path, default=ROOT)
    parser.add_argument("--schema", type=Path, default=DEFAULT_SCHEMA)
    parser.add_argument("--contract", type=Path, default=DEFAULT_CONTRACT)
    parser.add_argument("--strict", action="store_true", help="Run full repo verification and negative self-tests.")
    args = parser.parse_args()

    repo_root = args.repo_root.resolve()
    schema = load_json_strict(args.schema.resolve())
    contract = load_json_strict(args.contract.resolve())

    errors, summary = validate_contract_semantics(contract, schema, repo_root, check_repo_files=True)
    errors.extend(run_negative_self_tests(contract, schema, repo_root))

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
        f"(default HostSystemFont active cap: {summary['default_mode_byte_sum']} B) [OK]"
    )
    print(
        f"  js_loader_gzip_actual : {summary['measured_js_plus_transfer_gzip']:6d} / "
        f"{summary['js_loader_cap_bytes']:6d} B "
        f"(web/runtime shipped={summary['shipped_web_runtime_gzip']} B, "
        f"all *.mjs={summary['all_web_runtime_glob_gzip']} B) [OK]"
    )
    for pid, ms in summary["latency_phase_sums_ms"].items():  # type: ignore[union-attr]
        print(f"  latency_{pid:28s}: {ms:4d} / <{MAX_COLD_FIRST_FRAME_MS} ms [OK]")
    print(
        f"[web-pal-gate] PASS (schema + {summary['import_count']} Wasm signatures + "
        f"{len(contract['consistency_matrix'])}-row red-line matrix + 8 negative self-tests)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())

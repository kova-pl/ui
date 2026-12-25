#!/usr/bin/env python3
"""Enforce monotonic unsafe / UnsafeCell / extern "C" and capability isolation ratchets for Kova UI."""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path

from check_ui_layer_boundaries import (
    WORKSPACE_PACKAGES,
    load_workspace_partition,
    mask_non_code,
    parse_package_manifest,
)

UNSAFE_RE = re.compile(r"\bunsafe\b")
UNSAFE_CELL_RE = re.compile(r"\bUnsafeCell\b")
EXTERN_RE = re.compile(r"\bextern\b")


def count_file_metrics(path: Path) -> dict[str, int]:
    code = mask_non_code(path.read_text(encoding="utf-8"))
    return {
        "unsafe": len(UNSAFE_RE.findall(code)),
        "unsafe_cell": len(UNSAFE_CELL_RE.findall(code)),
        "extern": len(EXTERN_RE.findall(code)),
    }


def audit(repo: Path, ratchet_path: Path, strict: bool, emit_json: bool) -> int:
    ratchet = json.loads(ratchet_path.read_text(encoding="utf-8"))
    owners, pkg_x_files, partition_errors = load_workspace_partition(repo)

    violations: list[str] = list(partition_errors)
    headroom: list[str] = []

    # 1. Verify workspace package manifest capability isolation & clean packages/*/src/** entry points.
    if strict:
        allowed_top_keys = {
            "schema_version",
            "policy",
            "forbidden_capabilities_by_package",
            "totals",
            "packages",
            "file_caps",
        }
        unknown_keys = sorted(set(ratchet.keys()) - allowed_top_keys)
        if unknown_keys:
            violations.append(f"ui_safety_ratchet.json: unknown top-level keys in --strict mode: {unknown_keys}")
        if not ratchet.get("file_caps") and len(owners) > 10:
            violations.append("ui_safety_ratchet.json: --strict requires non-empty `file_caps` for production workspace")

    forbidden_caps = ratchet.get("forbidden_capabilities_by_package", {})
    for pkg_dir, _mod, _rank in WORKSPACE_PACKAGES:
        manifest_path = repo / "packages" / pkg_dir / "mod.kova"
        if manifest_path.is_file():
            manifest = parse_package_manifest(manifest_path)
            if not manifest["has_capabilities"]:
                violations.append(
                    f"packages/{pkg_dir}/mod.kova: missing required `capabilities: [...]` declaration"
                )
            caps = set(manifest["capabilities"])
            banned = set(forbidden_caps.get(pkg_dir, []))
            bad_caps = sorted(caps & banned)
            if bad_caps:
                violations.append(
                    f"packages/{pkg_dir}/mod.kova: forbidden capabilities declared: {bad_caps}"
                )
            if manifest["has_allow_unsafe"] and pkg_dir in ("app-sdk", "ui-kit"):
                bad_unsafe = sorted(set(manifest["allow_unsafe"]) & {"ffi", "mem"})
                if bad_unsafe:
                    violations.append(
                        f"packages/{pkg_dir}/mod.kova: forbidden allow_unsafe categories declared: {bad_unsafe}"
                    )
        pkg_src_dir = repo / "packages" / pkg_dir / "src"
        if pkg_src_dir.is_dir():
            for src_file in sorted(pkg_src_dir.rglob("*.kova")):
                m = count_file_metrics(src_file)
                rel = src_file.relative_to(repo).as_posix()
                if m["unsafe"] > 0 or m["unsafe_cell"] > 0 or m["extern"] > 0:
                    violations.append(
                        f"{rel}: workspace package src entry must have 0 unsafe/UnsafeCell/extern (got {m})"
                    )

    # 2. Measure every x/** file grouped by its owning workspace package.
    pkg_totals: dict[str, dict[str, int]] = {}
    file_metrics: dict[str, dict[str, int]] = {}
    total_x_unsafe = 0
    total_non_pal_unsafe = 0
    total_x_unsafe_cell = 0
    total_x_extern = 0

    for pkg_dir, _mod, _rank in WORKSPACE_PACKAGES:
        u_sum = uc_sum = ex_sum = 0
        files = pkg_x_files.get(pkg_dir, [])
        for rel in files:
            m = count_file_metrics(repo / rel)
            file_metrics[rel] = m
            u_sum += m["unsafe"]
            uc_sum += m["unsafe_cell"]
            ex_sum += m["extern"]
        pkg_totals[pkg_dir] = {
            "files": len(files),
            "unsafe": u_sum,
            "unsafe_cell": uc_sum,
            "extern": ex_sum,
        }
        total_x_unsafe += u_sum
        total_x_unsafe_cell += uc_sum
        total_x_extern += ex_sum
        if pkg_dir != "ui-pal":
            total_non_pal_unsafe += u_sum

    # 3. Enforce per-package ceilings (especially 0 extern on app-sdk & ui-kit).
    pkg_caps = ratchet.get("packages", {})
    for pkg_dir, _mod, _rank in WORKSPACE_PACKAGES:
        actual = pkg_totals[pkg_dir]
        cap = pkg_caps.get(pkg_dir, {})
        for metric, cap_key in (
            ("unsafe", "unsafe_max"),
            ("unsafe_cell", "unsafe_cell_max"),
            ("extern", "extern_max"),
        ):
            limit = cap.get(cap_key)
            if limit is None:
                violations.append(f"ui_safety_ratchet.json: missing {pkg_dir}.{cap_key}")
                continue
            if actual[metric] > limit:
                violations.append(
                    f"package `{pkg_dir}` {metric} count {actual[metric]} exceeds ratchet ceiling {limit}"
                )
            elif actual[metric] < limit:
                headroom.append(
                    f"package `{pkg_dir}` {metric} improved ({actual[metric]} < {limit}); lower ratchet ceiling"
                )

    # 4. Enforce global ceilings across x/**.
    totals_actual = {
        "x_unsafe_cell": total_x_unsafe_cell,
        "non_pal_unsafe": total_non_pal_unsafe,
        "x_unsafe": total_x_unsafe,
        "x_extern": total_x_extern,
    }
    totals_cap = ratchet.get("totals", {})
    for key, cap_key in (
        ("x_unsafe_cell", "x_unsafe_cell_max"),
        ("non_pal_unsafe", "non_pal_unsafe_max"),
        ("x_unsafe", "x_unsafe_max"),
        ("x_extern", "x_extern_max"),
    ):
        limit = totals_cap.get(cap_key)
        if limit is None:
            violations.append(f"ui_safety_ratchet.json: missing totals.{cap_key}")
            continue
        if totals_actual[key] > limit:
            violations.append(
                f"total `{key}` count {totals_actual[key]} exceeds ratchet ceiling {limit}"
            )
        elif totals_actual[key] < limit:
            headroom.append(
                f"total `{key}` improved ({totals_actual[key]} < {limit}); lower ratchet ceiling"
            )

    # 5. Enforce targeted hot-spot file caps.
    for rel, cap in sorted(ratchet.get("file_caps", {}).items()):
        actual = file_metrics.get(rel)
        if actual is None:
            violations.append(f"ui_safety_ratchet.json: file_caps target `{rel}` not found in x/")
            continue
        for metric, cap_key in (
            ("unsafe", "unsafe_max"),
            ("unsafe_cell", "unsafe_cell_max"),
            ("extern", "extern_max"),
        ):
            if cap_key in cap and actual[metric] > cap[cap_key]:
                violations.append(
                    f"{rel}: {metric} count {actual[metric]} exceeds file cap {cap[cap_key]}"
                )

    report = {
        "status": "FAIL" if violations else "PASS",
        "strict": strict,
        "totals": totals_actual,
        "packages": pkg_totals,
        "violations": violations,
        "headroom": headroom,
    }

    if emit_json:
        print(json.dumps(report, indent=2))
    else:
        for v in violations:
            print(f"ERROR: {v}", file=sys.stderr)
        for h in headroom:
            print(f"NOTE: {h}")
        print(
            "UI safety ratchet: "
            f"x/ UnsafeCell={total_x_unsafe_cell}/{totals_cap.get('x_unsafe_cell_max')}, "
            f"non-PAL unsafe={total_non_pal_unsafe}/{totals_cap.get('non_pal_unsafe_max')}, "
            f"app-sdk extern={pkg_totals['app-sdk']['extern']}/0, "
            f"ui-kit extern={pkg_totals['ui-kit']['extern']}/0, "
            f"violations={len(violations)}"
        )

    return 1 if violations else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--strict", action="store_true", help="Enable strict enforcement mode")
    parser.add_argument("--json", action="store_true", help="Emit JSON report")
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[1]
    ratchet_path = repo / "scripts" / "ui_safety_ratchet.json"
    return audit(repo, ratchet_path, strict=args.strict, emit_json=args.json)


if __name__ == "__main__":
    sys.exit(main())

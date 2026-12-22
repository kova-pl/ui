#!/usr/bin/env python3
"""De-C++ Wave 2 quantitative ratchet, frozen-ABI SHA-256, and dependency gate (P-KOV-166)."""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path

NATIVE_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx", ".m", ".mm"}


def count_lines(root: Path) -> int:
    if not root.exists():
        return 0
    if root.is_file():
        return len(root.read_bytes().splitlines()) if root.suffix in NATIVE_EXTS else 0
    total = 0
    for p in sorted(root.rglob("*")):
        if p.is_file() and p.suffix in NATIVE_EXTS:
            total += len(p.read_bytes().splitlines())
    return total


def native_files(root: Path) -> list[Path]:
    if not root.exists():
        return []
    return sorted(
        p for p in root.rglob("*")
        if p.is_file() and p.suffix in NATIVE_EXTS
    )


def double_track_errors(repo: Path, cfg: dict) -> list[str]:
    ratchet = cfg.get("ratchets", {}).get("zero_double_track", {})
    errors: list[str] = []
    forbidden_suffixes = tuple(ratchet.get("forbidden_directory_suffixes", ()))
    roots = [repo / rel for rel in ratchet.get("roots", ("src", "include", "tests", "x"))]
    for root in roots:
        if not root.exists():
            continue
        for path in sorted(p for p in root.rglob("*") if p.is_dir()):
            if path.name.endswith(forbidden_suffixes):
                errors.append(
                    f"G1 zero-double-track violation: forbidden parallel directory "
                    f"{path.relative_to(repo)}"
                )

    versioned_allowlist = set(ratchet.get("legacy_file_allowlist", ()))
    duplicate_allowlist = {
        frozenset(paths) for paths in ratchet.get("duplicate_path_sets", ())
    }
    files: list[Path] = []
    for root in roots:
        if root.exists():
            files.extend(p for p in root.rglob("*") if p.is_file())

    by_stem: dict[str, list[Path]] = {}
    for path in sorted(files):
        relative = str(path.relative_to(repo))
        stem = path.stem
        if any(stem.endswith(suffix) for suffix in forbidden_suffixes):
            if relative not in versioned_allowlist:
                errors.append(
                    f"G2 zero-double-track violation: new standalone versioned file {relative}"
                )
        core_stem = next(
            (stem[: -len(suffix)] for suffix in forbidden_suffixes if stem.endswith(suffix)),
            stem,
        )
        by_stem.setdefault(core_stem, []).append(path)

    for core_stem, paths in sorted(by_stem.items()):
        directories = {path.parent for path in paths}
        if len(directories) < 2:
            continue
        relative_paths = frozenset(str(path.relative_to(repo)) for path in paths)
        if relative_paths not in duplicate_allowlist:
            rendered = ", ".join(sorted(relative_paths))
            errors.append(
                f"G3 zero-double-track violation: duplicate core stem {core_stem!r} across directories ({rendered})"
            )
    return errors


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify kova-pl/ui De-C++ Wave 2 budgets and frozen ABIs.")
    parser.add_argument("--repo-root", default=str(Path(__file__).resolve().parents[1]))
    parser.add_argument("--config", default=None)
    parser.add_argument("--strict", action="store_true", help="Fail on any budget or invariant violation.")
    args = parser.parse_args()

    repo = Path(args.repo_root).resolve()
    cfg_path = Path(args.config) if args.config else repo / "scripts" / "decpp_budget.json"
    cfg = json.loads(cfg_path.read_text(encoding="utf-8"))

    errors: list[str] = []

    for rel, expected_sha in cfg.get("frozen_sha256", {}).items():
        fp = repo / rel
        if not fp.is_file():
            errors.append(f"missing frozen file: {rel}")
            continue
        actual_sha = sha256_file(fp)
        if actual_sha != expected_sha:
            errors.append(f"frozen SHA-256 mismatch for {rel}: expected {expected_sha}, got {actual_sha}")

    budgets = cfg["budgets"]
    measured = {
        "src_native_total": (count_lines(repo / "src"), budgets["src_native_total_max"]),
        "src_pal": (count_lines(repo / "src" / "pal"), budgets["src_pal_max"]),
        "src_ui": (count_lines(repo / "src" / "ui"), budgets["src_ui_max"]),
        "src_obs": (count_lines(repo / "src" / "obs"), budgets.get("src_obs_max", 0)),
        "src_ui_host": (count_lines(repo / "src" / "ui_host"), budgets["src_ui_host_max"]),
        "src_runtime": (count_lines(repo / "src" / "runtime"), budgets["src_runtime_max"]),
        "include_kova": (count_lines(repo / "include" / "kova"), budgets["include_kova_max"]),
        "include_kova_ui": (count_lines(repo / "include" / "kova" / "ui"), budgets["include_kova_ui_max"]),
        "include_kova_obs": (count_lines(repo / "include" / "kova" / "obs"), budgets.get("include_kova_obs_max", 0)),
        "include_kova_ui_host": (count_lines(repo / "include" / "kova" / "ui_host"), budgets["include_kova_ui_host_max"]),
        "tests_native": (count_lines(repo / "tests"), budgets["tests_native_max"]),
        "third_party_yyjson": (count_lines(repo / "third_party" / "yyjson"), budgets["third_party_yyjson_max"]),
        "src_all_native": (count_lines(repo / "src"), budgets["src_all_native_max"]),
        "include_all_native": (count_lines(repo / "include"), budgets["include_all_native_max"]),
    }

    errors.extend(double_track_errors(repo, cfg))
    print(f"[decpp-gate] milestone={cfg.get('milestone', '?')}")
    for key, (val, cap) in measured.items():
        status = "OK" if val <= cap else "OVER"
        print(f"  {key:22s}: {val:6d} / {cap:6d} [{status}]")
        if val > cap:
            errors.append(f"budget exceeded for {key}: {val} > {cap}")

    if budgets["src_ui_max"] == 0 and (repo / "src" / "ui").exists():
        if any((repo / "src" / "ui").rglob("*")):
            errors.append("src/ui directory still contains files despite 0 LOC budget")
    if budgets.get("src_obs_max", 0) == 0 and (repo / "src" / "obs").exists():
        if any((repo / "src" / "obs").rglob("*")):
            errors.append("src/obs directory still contains files despite 0 LOC budget (use std.obs)")
    if budgets["include_kova_ui_max"] == 0 and (repo / "include" / "kova" / "ui").exists():
        if any((repo / "include" / "kova" / "ui").rglob("*")):
            errors.append("include/kova/ui directory still contains files despite 0 LOC budget")
    if budgets.get("include_kova_obs_max", 0) == 0 and (repo / "include" / "kova" / "obs").exists():
        if any((repo / "include" / "kova" / "obs").rglob("*")):
            errors.append("include/kova/obs directory still contains files despite 0 LOC budget (use std.obs)")
    if budgets["third_party_yyjson_max"] == 0 and (repo / "third_party" / "yyjson").exists():
        errors.append("third_party/yyjson directory still exists despite 0 LOC budget")

    root_cmake = (repo / "CMakeLists.txt").read_text(encoding="utf-8")
    android_cmake = (repo / "packaging/android/CMakeLists.txt").read_text(encoding="utf-8")
    if cfg.get("forbid_production_yyjson", False):
        if "yyjson" in android_cmake:
            errors.append("Android packaging must not reference yyjson")
        if "kova_yyjson" in root_cmake:
            errors.append("root CMakeLists.txt must not define or link kova_yyjson in production targets")
        for prod_dir in (repo / "src", repo / "include"):
            for fp in prod_dir.rglob("*"):
                if fp.is_file() and fp.suffix in NATIVE_EXTS and "yyjson" in fp.read_text(encoding="utf-8"):
                    errors.append(f"production source references yyjson: {fp.relative_to(repo)}")

    if cfg.get("forbid_production_icu", False):
        if "ICU::" in android_cmake or "find_package(ICU" in android_cmake:
            errors.append("Android packaging must not reference ICU")
        if "ICU::" in root_cmake or "find_package(ICU" in root_cmake:
            errors.append("root CMakeLists.txt must not reference ICU::* or find_package(ICU)")
        for prod_dir in (repo / "src", repo / "include"):
            for fp in prod_dir.rglob("*"):
                if fp.is_file() and fp.suffix in NATIVE_EXTS:
                    txt = fp.read_text(encoding="utf-8")
                    if "unicode/u" in txt or "icu.h" in txt:
                        errors.append(f"production source references ICU headers: {fp.relative_to(repo)}")

    scene_pal = (repo / "include" / "kova" / "pal" / "kova_scene_pal.h").read_text(encoding="utf-8")
    if "kova/ui/" in scene_pal:
        errors.append("include/kova/pal/kova_scene_pal.h must not depend on include/kova/ui/*")

    if errors:
        for err in errors:
            print(f"[decpp-gate] ERROR: {err}", file=sys.stderr)
        return 1
    print("[decpp-gate] PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())

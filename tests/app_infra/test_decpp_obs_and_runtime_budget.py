#!/usr/bin/env python3
"""Regression tests for KOV-1388: 0-LOC src/obs ratchet and runtime shim deduplication."""

from __future__ import annotations

import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
CHECK_SCRIPT = REPO_ROOT / "scripts" / "check_decpp_budget.py"
BUDGET_JSON = REPO_ROOT / "scripts" / "decpp_budget.json"


class DecppObsAndRuntimeBudgetTest(unittest.TestCase):
    def test_repo_passes_strict_budget_gate(self) -> None:
        res = subprocess.run(
            [sys.executable, str(CHECK_SCRIPT), "--strict"],
            cwd=REPO_ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            check=False,
        )
        self.assertEqual(res.returncode, 0, msg=f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
        self.assertIn("src_obs", res.stdout)
        self.assertIn("include_kova_obs", res.stdout)
        self.assertIn("[decpp-gate] PASS", res.stdout)

    def test_dead_runtime_shims_removed_and_budget_tightened(self) -> None:
        self.assertFalse((REPO_ROOT / "include" / "kova" / "runtime" / "sdk_process.h").exists())
        self.assertFalse((REPO_ROOT / "include" / "kova" / "runtime" / "sdk_types.h").exists())
        self.assertFalse((REPO_ROOT / "src" / "obs").exists())
        self.assertFalse((REPO_ROOT / "include" / "kova" / "obs").exists())

        cfg = json.loads(BUDGET_JSON.read_text(encoding="utf-8"))
        self.assertEqual(cfg["budgets"]["src_obs_max"], 0)
        self.assertEqual(cfg["budgets"]["include_kova_obs_max"], 0)
        self.assertLessEqual(cfg["budgets"]["include_kova_max"], 787)

    def test_reintroducing_src_obs_fails_gate(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fake_repo = Path(tmp) / "ui"
            for rel in (
                "scripts/decpp_budget.json",
                "CMakeLists.txt",
                "packaging/android/CMakeLists.txt",
                "include/kova/pal/kova_scene_pal.h",
            ):
                dst = fake_repo / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)

            obs_stub = fake_repo / "src" / "obs" / "legacy_obs.cpp"
            obs_stub.parent.mkdir(parents=True, exist_ok=True)
            obs_stub.write_text("int legacy_obs_stub() { return 0; }\n", encoding="utf-8")

            res = subprocess.run(
                [sys.executable, str(CHECK_SCRIPT), "--repo-root", str(fake_repo), "--strict"],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                check=False,
            )
            self.assertNotEqual(res.returncode, 0, "Gate must fail when src/obs is reintroduced")
            self.assertIn("src_obs", res.stderr)

    def test_zero_double_track_rejects_versioned_parallel_directory(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fake_repo = Path(tmp) / "ui"
            for rel in (
                "scripts/decpp_budget.json",
                "CMakeLists.txt",
                "packaging/android/CMakeLists.txt",
                "include/kova/pal/kova_scene_pal.h",
            ):
                dst = fake_repo / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)
            (fake_repo / "src" / "renderer_v2").mkdir(parents=True)
            (fake_repo / "src" / "renderer_v2" / "placeholder.cpp").write_text("", encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(CHECK_SCRIPT), "--repo-root", str(fake_repo), "--strict"],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                check=False,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("G1", res.stderr)

    def test_zero_double_track_rejects_suffixed_file_with_legacy_peer(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fake_repo = Path(tmp) / "ui"
            for rel in (
                "scripts/decpp_budget.json",
                "CMakeLists.txt",
                "packaging/android/CMakeLists.txt",
                "include/kova/pal/kova_scene_pal.h",
            ):
                dst = fake_repo / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)
            (fake_repo / "src").mkdir(parents=True)
            (fake_repo / "src" / "renderer.cpp").write_text("", encoding="utf-8")
            (fake_repo / "src" / "renderer_v3.cpp").write_text("", encoding="utf-8")
            res = subprocess.run(
                [sys.executable, str(CHECK_SCRIPT), "--repo-root", str(fake_repo), "--strict"],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                check=False,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("G2", res.stderr)

    def test_reintroducing_include_kova_obs_fails_gate(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fake_repo = Path(tmp) / "ui"
            for rel in (
                "scripts/decpp_budget.json",
                "CMakeLists.txt",
                "packaging/android/CMakeLists.txt",
                "include/kova/pal/kova_scene_pal.h",
            ):
                dst = fake_repo / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)

            obs_hdr = fake_repo / "include" / "kova" / "obs" / "legacy_obs.h"
            obs_hdr.parent.mkdir(parents=True, exist_ok=True)
            obs_hdr.write_text("#pragma once\nint legacy_obs_stub(void);\n", encoding="utf-8")

            res = subprocess.run(
                [sys.executable, str(CHECK_SCRIPT), "--repo-root", str(fake_repo), "--strict"],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                check=False,
            )
            self.assertNotEqual(res.returncode, 0, "Gate must fail when include/kova/obs is reintroduced")
            self.assertIn("include_kova_obs", res.stderr)


if __name__ == "__main__":
    unittest.main()

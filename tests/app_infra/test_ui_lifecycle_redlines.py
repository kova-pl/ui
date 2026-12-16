#!/usr/bin/env python3
"""Regression tests for `scripts/audit_ui_lifecycle_redlines.py` (`KOV-1761` / M4)."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
AUDIT_SCRIPT = REPO_ROOT / "scripts" / "audit_ui_lifecycle_redlines.py"
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import audit_ui_lifecycle_redlines as audit  # noqa: E402


class TestUiLifecycleRedlines(unittest.TestCase):
    def test_clean_entity_store_code_has_zero_violations(self) -> None:
        clean = """
        package x.ui.example
        import std.collections.entity_store.{EntityId, EntityStore}
        // Mentioning *mut or unsafe in a normal comment is ignored.
        pub struct WidgetId { pub entity: EntityId }
        @unique
        pub struct WidgetStore {
            entries: EntityStore[i64],
        }
        pub fn run(mut s: WidgetStore) -> i64 {
            let msg = "unsafe *mut BoundedVec[i64].new(1)"
            let _ = msg
            return s.entries.len()
        }
        """
        violations = []
        for idx, line in enumerate(clean.splitlines(), start=1):
            violations.extend(audit.scan_line("x/ui/clean.kova", idx, line))
        self.assertEqual(violations, [])

    def test_detects_raw_pointers_and_unsafe(self) -> None:
        bad = """
        struct Bad { p: *mut i64, q: *const u8 }
        fn f(addr: usize) -> i64 {
            let p = unsafe { ptr.from_addr[*mut i64](addr) }
            return unsafe { ptr_load[i64](0, 0) }
        }
        """
        rules = []
        for idx, line in enumerate(bad.splitlines(), start=1):
            rules.extend(v.rule for v in audit.scan_line("x/ui/bad.kova", idx, line))
        self.assertIn(audit.RULE_RAW_POINTER, rules)
        self.assertIn(audit.RULE_UNSAFE, rules)

    def test_detects_single_element_vec_and_bounded_vec(self) -> None:
        bad = """
        let cell1 = BoundedVec[u32].new(1)
        let cell2 = BoundedVec[bool].with_capacity(1)
        let cell3 = Vec[i64].with_capacity(1)
        let ok_multi = BoundedVec[u32].new(8)
        let ok_vec = Vec[i64].with_capacity(16)
        """
        found = []
        for idx, line in enumerate(bad.splitlines(), start=1):
            found.extend(audit.scan_line("x/ui/cells.kova", idx, line))
        self.assertEqual(len(found), 3)
        self.assertTrue(all(v.rule == audit.RULE_SINGLE_ELEM_CONTAINER for v in found))

    def test_detects_diagnostic_suppression(self) -> None:
        bad = """
        @allow(ownership_escape)
        fn bypass_a() -> void {}
        // kova:ignore borrow_check
        fn bypass_b() -> void {}
        // nolint
        fn bypass_c() -> void {}
        """
        found = []
        for idx, line in enumerate(bad.splitlines(), start=1):
            found.extend(audit.scan_line("x/ui/diag.kova", idx, line))
        self.assertEqual(len(found), 3)
        self.assertTrue(all(v.rule == audit.RULE_DIAG_SUPPRESSION for v in found))

    def test_baseline_ratchet_blocks_new_violations_and_allows_reductions(self) -> None:
        baseline = {
            "x/ui/legacy.kova": {
                audit.RULE_RAW_POINTER: 2,
                audit.RULE_UNSAFE: 2,
                audit.RULE_SINGLE_ELEM_CONTAINER: 1,
                audit.RULE_DIAG_SUPPRESSION: 0,
            }
        }
        # Regression on legacy file + new file with violation.
        current_bad = {
            "x/ui/legacy.kova": {
                audit.RULE_RAW_POINTER: 3,
                audit.RULE_UNSAFE: 1,
                audit.RULE_SINGLE_ELEM_CONTAINER: 1,
                audit.RULE_DIAG_SUPPRESSION: 0,
            },
            "x/ui/new_widget.kova": {
                audit.RULE_RAW_POINTER: 0,
                audit.RULE_UNSAFE: 0,
                audit.RULE_SINGLE_ELEM_CONTAINER: 1,
                audit.RULE_DIAG_SUPPRESSION: 0,
            },
        }
        regressions, improvements = audit.check_against_baseline(
            current_bad, baseline, ["x/ui/legacy.kova", "x/ui/new_widget.kova"]
        )
        self.assertEqual(len(regressions), 2)
        self.assertEqual(len(improvements), 1)

    def test_paragraph_cache_lease_passes_strict_zero_violations(self) -> None:
        proc = subprocess.run(
            [
                sys.executable,
                str(AUDIT_SCRIPT),
                "--strict",
                "--targets",
                "x/ui/paragraph_cache_lease.kova",
                "tests/pure_kova/test_paragraph_cache_lease.kova",
            ],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)

    def test_repo_baseline_ratchet_passes(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(AUDIT_SCRIPT), "--json"],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(proc.returncode, 0, msg=proc.stdout + proc.stderr)
        data = json.loads(proc.stdout)
        self.assertTrue(data["pass"])
        self.assertEqual(data["regressions"], [])

    def test_strict_cli_fails_on_temp_violation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bad_file = Path(tmp) / "bad.kova"
            bad_file.write_text("fn x() -> void { let c = BoundedVec[i64].new(1) }\n", encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(AUDIT_SCRIPT), "--strict", "--targets", str(bad_file)],
                cwd=REPO_ROOT,
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 1)


if __name__ == "__main__":
    unittest.main()

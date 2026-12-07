import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KOVA_PATH = ROOT / "x/infra/render/vector_effects.kova"
CONTRACT_PATH = ROOT / "contracts/app-infra/r5-vector-effects/vector-effects.v1.json"
ADR_PATH = ROOT / "contracts/app-infra/r5-vector-effects/ADR-R5-vector-effects.md"


class TestR5Contract(unittest.TestCase):
    def setUp(self):
        self.kova_src = KOVA_PATH.read_text(encoding="utf-8")
        self.contract = json.loads(CONTRACT_PATH.read_text(encoding="utf-8"))
        self.adr = ADR_PATH.read_text(encoding="utf-8")

    def test_invariants_and_metadata(self):
        self.assertEqual(self.contract["issue_id"], "KOV-967")
        self.assertEqual(self.contract["code_id"], "R5")
        inv = self.contract["invariants"]
        self.assertTrue(inv["kova_first"])
        self.assertTrue(inv["c_abi_only"])
        self.assertTrue(inv["binary_dependency_first"])
        self.assertTrue(inv["forbid_implicit_foreign_build"])
        self.assertTrue(inv["preserve_existing_ui_semantics"])
        self.assertGreaterEqual(len(self.contract["acceptance_gates"]), 2)
        self.assertGreaterEqual(len(self.contract["negative_cases"]), 2)

    def test_kova_symbols_and_no_foreign_build_calls(self):
        self.assertIn("package x.infra.render", self.kova_src)
        self.assertIn('LINEAR_ISSUE: String = "KOV-967"', self.kova_src)
        for sym in ['PathTessellationMode', 'VectorEffectSpec', 'verify_vector_display_list']:
            self.assertIn(sym, self.kova_src)
        for forbidden in ["cargo build", "cmake --build", "zig build", "rustc "]:
            self.assertNotIn(forbidden, self.kova_src.lower())

    def test_negative_cases_are_fail_closed(self):
        for case in self.contract["negative_cases"]:
            self.assertTrue(case.get("fail_closed", False), msg=case.get("name"))
            self.assertTrue(bool(case.get("expected_error")), msg=case.get("name"))

    def test_adr_documents_issue_and_gates(self):
        self.assertIn("KOV-967", self.adr)
        self.assertIn("Kova First", self.adr)



if __name__ == "__main__":
    unittest.main()

import json
import subprocess
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HARNESS = ROOT / "research/app-infra/x1-embedding/reproduce_x1.py"
ADR_PATH = ROOT / "research/app-infra/x1-embedding/ADR-X1-embedding-feasibility.md"


class TestX1EmbeddingExperiment(unittest.TestCase):
    def test_reproducible_harness_output(self):
        res = subprocess.run([sys.executable, str(HARNESS)], text=True, capture_output=True, check=True)
        summary = json.loads(res.stdout)
        self.assertEqual(summary["candidate_count"], 4)
        self.assertTrue(summary["all_precompiled_available"])
        self.assertTrue(summary["airspace_limits_documented"])
        self.assertTrue(summary["ime_documented"])
        self.assertTrue(summary["v1_macos_decided"])
        self.assertTrue(summary["v2_desktop_decided"])

    def test_adr_covers_airspace_and_v1_v2_roadmap(self):
        adr = ADR_PATH.read_text(encoding="utf-8")
        self.assertIn("CAMetalLayer", adr)
        self.assertIn("DirectComposition", adr)
        self.assertIn("airspace", adr.lower())


if __name__ == "__main__":
    unittest.main()

import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KOVA_PATH = ROOT / "x/infra/text/contract.kova"
GOLDEN_PATH = ROOT / "contracts/app-infra/t1-text-contract/fixtures/shaped_run_golden.v1.json"


def compute_caret_stops(glyphs, dpi_scale):
    if dpi_scale <= 0:
        raise ValueError("InvalidDpiScale")
    stops = [{"byte_offset": 0, "x_logical": 0.0, "x_device": 0.0}]
    acc = 0.0
    prev_cluster = -1
    for g in glyphs:
        if g["cluster"] < prev_cluster:
            raise ValueError("ClusterOutOfOrder")
        prev_cluster = g["cluster"]
        acc += g["x_advance_logical"]
        stops.append({
            "byte_offset": g["cluster"] + 1,
            "x_logical": round(acc, 4),
            "x_device": round(acc * dpi_scale, 4),
        })
    return stops


class TestT1TextContract(unittest.TestCase):
    def setUp(self):
        self.golden = json.loads(GOLDEN_PATH.read_text(encoding="utf-8"))
        self.src = KOVA_PATH.read_text(encoding="utf-8")

    def test_deterministic_caret_and_dpi_reproducibility(self):
        stops_a = compute_caret_stops(self.golden["glyphs"], self.golden["dpi_scale"])
        stops_b = compute_caret_stops(self.golden["glyphs"], self.golden["dpi_scale"])
        self.assertEqual(stops_a, stops_b)
        self.assertEqual(stops_a, self.golden["caret_stops"])

    def test_invalid_dpi_and_cluster_order_rejected(self):
        with self.assertRaisesRegex(ValueError, "InvalidDpiScale"):
            compute_caret_stops(self.golden["glyphs"], 0.0)
        bad_glyphs = [
            {"glyph_id": 1, "cluster": 2, "x_advance_logical": 5.0},
            {"glyph_id": 2, "cluster": 1, "x_advance_logical": 5.0},
        ]
        with self.assertRaisesRegex(ValueError, "ClusterOutOfOrder"):
            compute_caret_stops(bad_glyphs, 2.0)

    def test_shared_with_x_ui_text_layout(self):
        self.assertIn("import x.ui.text_layout.{ByteRange, CaretHit, CaretMetrics}", self.src)
        self.assertIn("pub struct ShapedRun", self.src)


if __name__ == "__main__":
    unittest.main()

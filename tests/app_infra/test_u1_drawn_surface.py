import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
UI_KOVA = ROOT / "x/ui/ui.kova"
SHADER_KOVA = ROOT / "x/ui/shader.kova"
DRAWN_KOVA = ROOT / "x/infra/ui_drawn/draw_surface.kova"
GOLDEN_PATH = ROOT / "contracts/app-infra/u1-drawn-surface/fixtures/existing_ui_source_golden.v1.json"


class TestU1DrawnSurfaceContract(unittest.TestCase):
    def setUp(self):
        self.ui_src = UI_KOVA.read_text(encoding="utf-8")
        self.shader_src = SHADER_KOVA.read_text(encoding="utf-8")
        self.drawn_src = DRAWN_KOVA.read_text(encoding="utf-8")
        self.golden = json.loads(GOLDEN_PATH.read_text(encoding="utf-8"))

    def test_existing_primitive_kind_order_preserved(self):
        order = self.golden["existing_primitive_tags"]
        positions = [self.ui_src.index(f"    {name},") for name in order]
        self.assertEqual(positions, sorted(positions))

    def test_append_only_wire_tags_above_existing_range(self):
        existing_count = len(self.golden["existing_primitive_tags"])
        for name, tag in self.golden["append_only_ext_tags"].items():
            self.assertGreaterEqual(tag, existing_count, msg=name)

    def test_shader_view_and_canvas_factory_preserved(self):
        self.assertIn("pub fn ShaderView", self.shader_src)
        self.assertIn("kind: PrimitiveKind.Canvas", self.drawn_src)
        self.assertEqual(self.golden["shader_paint_order"], "background->shader->children")


if __name__ == "__main__":
    unittest.main()

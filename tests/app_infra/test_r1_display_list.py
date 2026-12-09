import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KOVA_PATH = ROOT / "x/infra/render/display_list.kova"
GOLDEN_PATH = ROOT / "contracts/app-infra/r1-display-list/fixtures/nested_clip_transform_golden.v1.json"

VALID_OPS = {
    "FillRect", "FillRoundedRect", "StrokeBorder",
    "DrawImage", "DrawGlyphRun", "PushClip", "PopClip",
    "PushTransform", "PopTransform",
}


def intersect_rect(a, b):
    x1 = max(a["x"], b["x"])
    y1 = max(a["y"], b["y"])
    x2 = min(a["x"] + a["w"], b["x"] + b["w"])
    y2 = min(a["y"] + a["h"], b["y"] + b["h"])
    return {"x": x1, "y": y1, "w": max(0.0, x2 - x1), "h": max(0.0, y2 - y1)}


def replay_display_list(dl):
    if len(dl["ops"]) > 65536:
        raise ValueError("OpCapacityExceeded")
    clip_stack = [dict(dl["local_bounds"])]
    tx_stack = [(0.0, 0.0)]
    draws = []
    for item in dl["ops"]:
        op = item.get("op")
        if op not in VALID_OPS:
            raise ValueError(f"InvalidOpcode:{op}")
        if op == "PushClip":
            if len(clip_stack) > 64:
                raise ValueError("ClipStackOverflow")
            tx, ty = tx_stack[-1]
            r = item["rect"]
            world = {"x": r["x"] + tx, "y": r["y"] + ty, "w": r["w"], "h": r["h"]}
            clip_stack.append(intersect_rect(clip_stack[-1], world))
        elif op == "PopClip":
            if len(clip_stack) <= 1:
                raise ValueError("ClipStackUnderflow")
            clip_stack.pop()
        elif op == "PushTransform":
            if len(tx_stack) > 64:
                raise ValueError("TransformStackOverflow")
            ptx, pty = tx_stack[-1]
            tx_stack.append((ptx + item["tx"], pty + item["ty"]))
        elif op == "PopTransform":
            if len(tx_stack) <= 1:
                raise ValueError("TransformStackUnderflow")
            tx_stack.pop()
        elif op == "FillRect":
            r, g, b, a = item["color"]
            if not (0.0 <= a <= 1.0 and 0.0 <= r <= a and 0.0 <= g <= a and 0.0 <= b <= a):
                raise ValueError("InvalidPremulColor")
            tx, ty = tx_stack[-1]
            rect = item["rect"]
            if rect["w"] < 0 or rect["h"] < 0:
                raise ValueError("InvalidBounds")
            draws.append({
                "rect": {"x": rect["x"] + tx, "y": rect["y"] + ty, "w": rect["w"], "h": rect["h"]},
                "clip": dict(clip_stack[-1]),
            })
    if len(clip_stack) != 1 or len(tx_stack) != 1:
        raise ValueError("UnbalancedStacksAtFinish")
    return draws


class TestR1DisplayListContract(unittest.TestCase):
    def setUp(self):
        self.golden = json.loads(GOLDEN_PATH.read_text(encoding="utf-8"))
        self.src = KOVA_PATH.read_text(encoding="utf-8")

    def test_nested_clip_transform_golden_and_roundtrip(self):
        encoded = json.dumps(self.golden, sort_keys=True)
        decoded = json.loads(encoded)
        draws = replay_display_list(decoded)
        self.assertEqual(len(draws), 1)
        self.assertEqual(draws[0]["rect"], self.golden["expected_resolved_draw_rect"])
        self.assertEqual(draws[0]["clip"], self.golden["expected_effective_clip"])

    def test_reject_invalid_ops_and_unbalanced_stacks_and_non_premul(self):
        bad_op = {"local_bounds": {"x": 0, "y": 0, "w": 100, "h": 100}, "ops": [{"op": "HackGpu"}]}
        with self.assertRaisesRegex(ValueError, "InvalidOpcode"):
            replay_display_list(bad_op)

        unbalanced = {"local_bounds": {"x": 0, "y": 0, "w": 100, "h": 100}, "ops": [{"op": "PushClip", "rect": {"x": 0, "y": 0, "w": 10, "h": 10}}]}
        with self.assertRaisesRegex(ValueError, "UnbalancedStacksAtFinish"):
            replay_display_list(unbalanced)

        bad_color = {
            "local_bounds": {"x": 0, "y": 0, "w": 100, "h": 100},
            "ops": [{"op": "FillRect", "rect": {"x": 0, "y": 0, "w": 10, "h": 10}, "color": [0.9, 0.0, 0.0, 0.5]}],
        }
        with self.assertRaisesRegex(ValueError, "InvalidPremulColor"):
            replay_display_list(bad_color)

    def test_no_webgpu_leakage_in_display_list(self):
        self.assertIn("package x.infra.render", self.src)
        self.assertNotIn("wgpu", self.src.lower())


if __name__ == "__main__":
    unittest.main()

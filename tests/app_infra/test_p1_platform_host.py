import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KOVA_PATH = ROOT / "x/infra/platform/host.kova"
SCHEMA_PATH = ROOT / "contracts/app-infra/p1-platform-host/platform-host.v1.schema.json"

CLOSE_SEQUENCE = [
    "Running",
    "CancelingChildren",
    "DetachingSurfaces",
    "FlushingEvents",
    "DestroyingWindow",
    "Stopped",
]


class VirtualHostHarness:
    def __init__(self, main_thread_id=1):
        self.main_thread_id = main_thread_id
        self.phase = "Running"
        self.surfaces = {}
        self.events = []

    def check_thread(self, tid):
        if tid != self.main_thread_id:
            raise RuntimeError("WrongThread")

    def logical_to_device(self, w, h, scale):
        s = scale if scale > 0 else 1.0
        return (int(w * s), int(h * s))

    def advance_close(self, next_phase):
        idx = CLOSE_SEQUENCE.index(self.phase)
        if idx + 1 >= len(CLOSE_SEQUENCE) or CLOSE_SEQUENCE[idx + 1] != next_phase:
            raise ValueError(f"InvalidCloseTransition: {self.phase} -> {next_phase}")
        self.phase = next_phase


class TestP1PlatformHostContract(unittest.TestCase):
    def setUp(self):
        self.src = KOVA_PATH.read_text(encoding="utf-8")
        self.schema = json.loads(SCHEMA_PATH.read_text(encoding="utf-8"))

    def test_zero_sdl_leakage_in_public_api(self):
        for line in self.src.splitlines():
            code = line.split("//", 1)[0]
            self.assertNotIn("SDL_", code)
            self.assertNotIn("sdl3", code.lower())

    def test_reuses_x_ui_events(self):
        self.assertIn("import x.ui.{KeyEvent, PointerEvent, WheelEvent}", self.src)
        self.assertEqual(self.schema["properties"]["event_model_source"]["const"], "x.ui.events")

    def test_virtual_host_close_order_and_thread_affinity(self):
        host = VirtualHostHarness(main_thread_id=42)
        host.check_thread(42)
        with self.assertRaises(RuntimeError):
            host.check_thread(99)
        with self.assertRaises(ValueError):
            host.advance_close("Stopped")
        for phase in CLOSE_SEQUENCE[1:]:
            host.advance_close(phase)
        self.assertEqual(host.phase, "Stopped")

    def test_logical_to_device_scale(self):
        host = VirtualHostHarness()
        self.assertEqual(host.logical_to_device(800.0, 600.0, 2.0), (1600, 1200))
        self.assertEqual(host.logical_to_device(800.0, 600.0, 0.0), (800, 600))


if __name__ == "__main__":
    unittest.main()

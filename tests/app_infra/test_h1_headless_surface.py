import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KOVA_PATH = ROOT / "x/infra/headless/surface.kova"
SCHEMA_PATH = ROOT / "contracts/app-infra/h1-headless-surface/headless-surface.v1.schema.json"


def validate_capture(spec, meta):
    if spec["has_os_window"]:
        return "HeadlessCannotOwnOsWindow"
    if meta["claimed_as_real_native"] and meta["capture_kind"] != "RealNativeWindow":
        return "MislabelledRealNativeCapture"
    kind = meta["capture_kind"]
    if kind == "SimSemantic":
        return "SemanticOnly"
    if kind == "SoftwareReference":
        return "DeterministicSoftwarePixels"
    if kind == "GpuOffscreen":
        return "OffscreenGpuPixels" if meta["pixels_available"] else "GpuOffscreenUnavailable"
    return "NativeControlUnavailableInHeadless"


class TestH1HeadlessSurfaceContract(unittest.TestCase):
    def setUp(self):
        self.src = KOVA_PATH.read_text(encoding="utf-8")
        self.schema = json.loads(SCHEMA_PATH.read_text(encoding="utf-8"))

    def test_forbid_mislabelling_sim_as_real_native(self):
        spec = {"has_os_window": False}
        meta = {"capture_kind": "SimSemantic", "claimed_as_real_native": True, "pixels_available": False}
        self.assertEqual(validate_capture(spec, meta), "MislabelledRealNativeCapture")

    def test_gpu_unavailable_and_native_control_limit(self):
        spec = {"has_os_window": False}
        self.assertEqual(
            validate_capture(spec, {"capture_kind": "GpuOffscreen", "claimed_as_real_native": False, "pixels_available": False}),
            "GpuOffscreenUnavailable",
        )
        self.assertEqual(
            validate_capture(spec, {"capture_kind": "RealNativeWindow", "claimed_as_real_native": True, "pixels_available": True}),
            "NativeControlUnavailableInHeadless",
        )
        self.assertEqual(
            validate_capture({"has_os_window": True}, {"capture_kind": "SoftwareReference", "claimed_as_real_native": False, "pixels_available": True}),
            "HeadlessCannotOwnOsWindow",
        )

    def test_valid_headless_capture_levels(self):
        spec = {"has_os_window": False}
        self.assertEqual(
            validate_capture(spec, {"capture_kind": "GpuOffscreen", "claimed_as_real_native": False, "pixels_available": True}),
            "OffscreenGpuPixels",
        )
        self.assertEqual(
            validate_capture(spec, {"capture_kind": "SoftwareReference", "claimed_as_real_native": False, "pixels_available": True}),
            "DeterministicSoftwarePixels",
        )
        self.assertIn("import x.ui.{UiClock}", self.src)


if __name__ == "__main__":
    unittest.main()

import json
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
KOVA_PATH = ROOT / "x/infra/graphics/webgpu.kova"
SCHEMA_PATH = ROOT / "contracts/app-infra/g1-webgpu-abi/webgpu-abi.v1.schema.json"


class GpuFsmHarness:
    def __init__(self, owner_thread=1):
        self.owner_thread = owner_thread
        self.device_state = "Alive"
        self.active_gen = 1
        self.frame_state = "Idle"
        self.buffer_map = "Unmapped"
        self.callback_queue = []

    def _check_device(self, handle_gen, tid):
        if tid != self.owner_thread:
            return "WrongOwnerThread"
        if handle_gen != self.active_gen:
            return "StaleHandleGeneration"
        if self.device_state == "Lost":
            return "DeviceLost"
        if self.device_state == "Destroyed":
            return "DeviceDestroyed"
        return "OK"

    def acquire(self, handle_gen=1, tid=1):
        err = self._check_device(handle_gen, tid)
        if err != "OK":
            return err
        if self.frame_state in ("Idle", "Presented"):
            self.frame_state = "Acquired"
            return "OK"
        return "DoublePresent"

    def present(self, handle_gen=1, tid=1):
        err = self._check_device(handle_gen, tid)
        if err != "OK":
            return err
        if self.frame_state == "Acquired":
            self.frame_state = "Presented"
            return "OK"
        if self.frame_state == "Presented":
            return "DoublePresent"
        return "FrameNotAcquired"

    def begin_map(self, handle_gen=1, tid=1):
        err = self._check_device(handle_gen, tid)
        if err != "OK":
            return err
        if self.buffer_map == "Unmapped":
            self.buffer_map = "MapPending"
            return "OK"
        return "BufferMapConflict"

    def enqueue_callback(self, kind, resumes_inline=False):
        if resumes_inline:
            return "DirectCoroutineResumeForbidden"
        self.callback_queue.append(kind)
        return "OK"


class TestG1WebGpuAbiContract(unittest.TestCase):
    def setUp(self):
        self.src = KOVA_PATH.read_text(encoding="utf-8")
        self.schema = json.loads(SCHEMA_PATH.read_text(encoding="utf-8"))

    def test_double_present_rejected(self):
        fsm = GpuFsmHarness()
        self.assertEqual(fsm.present(), "FrameNotAcquired")
        self.assertEqual(fsm.acquire(), "OK")
        self.assertEqual(fsm.present(), "OK")
        self.assertEqual(fsm.present(), "DoublePresent")

    def test_lost_device_and_stale_generation_rejected(self):
        fsm = GpuFsmHarness()
        self.assertEqual(fsm.acquire(handle_gen=999), "StaleHandleGeneration")
        fsm.device_state = "Lost"
        self.assertEqual(fsm.acquire(), "DeviceLost")
        self.assertEqual(fsm.begin_map(), "DeviceLost")

    def test_buffer_map_conflict_rejected(self):
        fsm = GpuFsmHarness()
        self.assertEqual(fsm.begin_map(), "OK")
        self.assertEqual(fsm.begin_map(), "BufferMapConflict")

    def test_callback_cannot_resume_coroutine_inline(self):
        fsm = GpuFsmHarness()
        self.assertEqual(fsm.enqueue_callback("QueueWorkDone", resumes_inline=True), "DirectCoroutineResumeForbidden")
        self.assertEqual(fsm.enqueue_callback("QueueWorkDone", resumes_inline=False), "OK")
        self.assertEqual(fsm.callback_queue, ["QueueWorkDone"])

    def test_kova_source_and_schema(self):
        self.assertIn("package x.infra.graphics", self.src)
        self.assertIn("DirectCoroutineResumeForbidden", self.src)
        self.assertIs(self.schema["properties"]["forbid_direct_coroutine_resume"]["const"], True)


if __name__ == "__main__":
    unittest.main()

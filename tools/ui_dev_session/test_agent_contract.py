"""Negative cases for the public observation and verification boundaries."""
import base64
import hashlib
from pathlib import Path
import unittest
from unittest.mock import Mock, patch

import agent_loop_cli as loop
import fixture_replay as replay
from edit_batch_builder import UiEditBatchBuildAdapter


class AgentContract(unittest.TestCase):
    def setUp(self):
        self.session = object.__new__(loop.AgentUiDevLoopSession)
        self.session._last_dom_widgets = None
        self.session._cdp_call = Mock()
        frame = dict(application_run_id="a", build_identity="build", code_epoch=2,
                     state_revision=7, frame_id=11)
        self.result = dict(
            frame=frame,
            barrier=dict(**frame, status="ready", envelope=dict(application_run_id="a", worktree_id="w"),
                         coherence_mode="atomic", source_revision="r",
                         content_sha256=hashlib.sha256(b"image").hexdigest()),
            image=base64.b64encode(b"image").decode(), root={"children": []})
        self.session._cdp_call.return_value = self.result

    def test_snapshot_one_call(self):
        self.assertTrue(self.session.wait_for_build()["ok"])
        self.session._cdp_call.assert_called_once()
        self.assertTrue(self.session._cdp_call.call_args.args[1]["snapshot"])

    def test_torn_frame(self):
        for key in self.result["frame"]:
            with self.subTest(key=key), patch.dict(self.result["frame"], {key: 99}):
                with self.assertRaisesRegex(loop.AgentLoopError, "incoherent"):
                    self.session.wait_for_build()
                self.assertIsNone(self.session._last_dom_widgets)

    def test_barrier_failure_class(self):
        for reason, category in [("requested build is not live", loop.FAILURE_STALE_TARGET),
                                 ("capture timed out", loop.FAILURE_CAPTURE)]:
            err = loop.classify_cdp_error("KovaDev.waitForFrameBarrier",
                                          {"code": -32007, "message": "FRAME_BARRIER_TIMEOUT: " + reason})
            self.assertEqual(err.failure_class, category)

    def test_bad_image(self):
        self.result["image"] = "YWJj"
        with self.assertRaisesRegex(loop.AgentLoopError, "digest"):
            self.session.wait_for_build()

    def test_ambiguity(self):
        self.session.client = Mock()
        self.session.client.locate_widgets.return_value = [Mock(backend_node_id=n) for n in (5, 7)]
        for role in ("button", "textbox"):
            with self.assertRaisesRegex(loop.AgentLoopError, "AMBIGUOUS") as err:
                self.session._resolve_widget(role=role, name="A")
            self.assertEqual(err.exception.cdp_code, -32002)
            self.assertEqual(err.exception.detail["candidates"], [5, 7])

    def test_layout_error(self):
        doc = {"root": {"backendNodeId": 7, "attributes": ["data-kova-instance-id", "a"]}}
        for msg in ("STALE_TARGET_OR_SESSION", "COORDINATE_OUT_OF_CLIP: scrolled"):
            self.session._cdp_call.side_effect = [doc, loop.AgentLoopError(loop.FAILURE_STALE_TARGET, msg)]
            if msg.startswith("STALE"):
                with self.assertRaisesRegex(loop.AgentLoopError, "STALE"):
                    self.session.snapshot(include_full_tree=False, include_layout=True)
            else:
                boxes = self.session.snapshot(include_full_tree=False, include_layout=True)["layout_boxes"]
                self.assertTrue(boxes["a"]["clipped_out_of_viewport"])

    def test_double_failure(self):
        with patch.object(replay, "register_and_enter_fixture"), patch.object(replay, "BoundedReplayRunner") as runner:
            runner.return_value.execute_bundle.return_value = dict(
                verified=False, application_run_id="a", business_state={}, scroll=0,
                rgba_sha256="a", png_sha256="b")
            result = replay.verify_dual_hot_and_clean(
                Mock(), Mock(), updated_source_revision="r", updated_build_identity="b", bundle=Mock())
            self.assertIn("cold_verification_failed", result["unexplained_regressions"])
            self.assertIn("hot_verification_failed", result["unexplained_regressions"])

    def test_missing_compiler(self):
        builder = UiEditBatchBuildAdapter(Mock(), kova_bin=Path("missing/kova"))
        self.assertFalse(builder._compile_frozen_snapshot(Path("."), ["main.kova"]).ok)


if __name__ == "__main__":
    unittest.main()

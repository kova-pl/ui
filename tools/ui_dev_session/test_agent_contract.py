"""Negative cases for the public observation and verification boundaries (KOV-1514)."""
import base64
import hashlib
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

import agent_loop_cli as loop
import fixture_replay as replay
from edit_batch_builder import UiEditBatchBuildAdapter


def _duplicate_inputs_doc(second_value: str = "old") -> dict:
    return {
        "root": {
            "backendNodeId": 1,
            "children": [
                {
                    "backendNodeId": 5,
                    "nodeValue": "keep",
                    "attributes": [
                        "data-kova-role", "textbox",
                        "data-kova-name", "Search",
                        "data-kova-instance-id", "inst_input_1",
                        "data-kova-template-id", "tpl_input",
                    ],
                },
                {
                    "backendNodeId": 7,
                    "nodeValue": second_value,
                    "attributes": [
                        "data-kova-role", "textbox",
                        "data-kova-name", "Search",
                        "data-kova-instance-id", "inst_input_2",
                        "data-kova-template-id", "tpl_input",
                    ],
                },
            ],
        }
    }


class AgentContract(unittest.TestCase):
    def setUp(self):
        self.session = object.__new__(loop.AgentUiDevLoopSession)
        self.session._last_dom_widgets = None
        self.session._cdp_call = Mock()
        self.session.manifest = {
            "identity": {"worktree_root": "/tmp/wt"},
            "host": {"backend": "gtk4"},
        }
        self.session.target_id = "tgt_1"
        self.session.session_id = "sid_1"
        self.session.action_log = []
        self.session.latency_log = []
        frame = dict(application_run_id="a", build_identity="build", code_epoch=2,
                     state_revision=7, frame_id=11)
        self.result = dict(
            frame=frame,
            barrier=dict(**frame, status="ready",
                         envelope=dict(application_run_id="a", worktree_id="w", provenance={}),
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

    def test_torn_frame_bounded_retry_recovers_or_rejects(self):
        torn = dict(self.result, frame=dict(self.result["frame"], frame_id=12))
        self.session._cdp_call.side_effect = [torn, self.result]
        obs = self.session.wait_for_build(max_torn_retries=1)
        self.assertTrue(obs["ok"])
        self.assertEqual(self.session._cdp_call.call_count, 2)

        self.session._last_dom_widgets = None
        self.session._cdp_call.reset_mock()
        self.session._cdp_call.side_effect = [torn, torn]
        with self.assertRaisesRegex(loop.AgentLoopError, "incoherent") as err:
            self.session.wait_for_build(max_torn_retries=1)
        self.assertEqual(err.exception.failure_class, loop.FAILURE_CAPTURE)
        self.assertEqual(self.session._cdp_call.call_count, 2)
        self.assertIsNone(self.session._last_dom_widgets)

    def test_verify_and_save_evidence_rejects_torn_frame(self):
        torn = dict(self.result, frame=dict(self.result["frame"], frame_id=99))
        self.session._cdp_call.return_value = torn
        with tempfile.TemporaryDirectory() as tmp:
            with self.assertRaisesRegex(loop.AgentLoopError, "incoherent") as err:
                self.session.verify_and_save_evidence(
                    tmp,
                    bundle_id="torn_bundle",
                    expected_widget_values={},
                )
            self.assertEqual(err.exception.failure_class, loop.FAILURE_CAPTURE)

    def test_barrier_failure_class(self):
        for reason, category in [("requested build is not live", loop.FAILURE_STALE_TARGET),
                                 ("capture timed out", loop.FAILURE_CAPTURE),
                                 ("torn observation", loop.FAILURE_CAPTURE)]:
            err = loop.classify_cdp_error("KovaDev.waitForFrameBarrier",
                                          {"code": -32007, "message": "FRAME_BARRIER_TIMEOUT: " + reason})
            self.assertEqual(err.failure_class, category)

    def test_bad_image(self):
        self.result["image"] = "YWJj"
        with self.assertRaisesRegex(loop.AgentLoopError, "digest"):
            self.session.wait_for_build()

    def test_runtime_evaluate_removed_and_rejected(self):
        self.assertFalse(hasattr(self.session, "evaluate"))
        self.assertFalse(hasattr(self.session, "runtime_evaluate"))
        err = loop.classify_cdp_error("Runtime.evaluate", {"code": -32001, "message": "UNSUPPORTED_CAPABILITY"})
        self.assertEqual(err.failure_class, loop.FAILURE_UNSUPPORTED)

    def test_ambiguity(self):
        self.session.client = Mock()
        self.session.client.locate_widgets.return_value = [Mock(backend_node_id=n) for n in (5, 7)]
        for role in ("button", "textbox"):
            with self.assertRaisesRegex(loop.AgentLoopError, "AMBIGUOUS") as err:
                self.session._resolve_widget(role=role, name="A")
            self.assertEqual(err.exception.cdp_code, -32002)
            self.assertEqual(err.exception.detail["candidates"], [5, 7])
            with self.assertRaisesRegex(loop.AgentLoopError, "AMBIGUOUS"):
                self.session.focus(role=role, name="A")
        with self.assertRaisesRegex(loop.AgentLoopError, "AMBIGUOUS"):
            self.session.fill("hello", role="textbox", name="A")

    def test_focus_disambiguates_by_backend_node_id_and_checks_receipt(self):
        doc = _duplicate_inputs_doc(second_value="old")
        self.session._cdp_call.side_effect = [
            {"quads": [[10, 10, 50, 10, 50, 30, 10, 30]]},
            doc,
            {},
        ]
        res = self.session.focus(role="textbox", name="Search", backend_node_id=7)
        self.assertTrue(res["ok"])
        self.assertEqual(res["backend_node_id"], 7)
        self.assertEqual(res["instance_id"], "inst_input_2")
        self.assertEqual(res["role"], "textbox")
        self.assertEqual(res["name"], "Search")
        self.assertEqual(self.session._cdp_call.call_args_list[2].args, ("DOM.focus", {"backendNodeId": 7}))

        # Mismatched role/name or missing node in DOM must fail as stale_target
        self.session._cdp_call.reset_mock()
        self.session._cdp_call.side_effect = [
            {"quads": [[10, 10, 50, 10, 50, 30, 10, 30]]},
            doc,
        ]
        with self.assertRaisesRegex(loop.AgentLoopError, "role mismatch"):
            self.session.focus(role="button", backend_node_id=7)

        self.session._cdp_call.reset_mock()
        self.session._cdp_call.side_effect = [
            {"quads": [[10, 10, 50, 10, 50, 30, 10, 30]]},
            doc,
            loop.AgentLoopError(loop.FAILURE_STALE_TARGET, "ACTION_OCCLUDED_OR_DISABLED: focus rejected", cdp_code=-32003),
        ]
        with self.assertRaisesRegex(loop.AgentLoopError, "focus rejected") as err:
            self.session.focus(backend_node_id=7)
        self.assertEqual(err.exception.cdp_code, -32003)

    def test_fill_by_backend_node_id_clears_replaces_and_syncs_second_duplicate_input(self):
        # Simulate stateful DOM + transient control state for two duplicate-named textboxes ("Search").
        state = {"inst_input_1": "keep", "inst_input_2": "old"}
        transient_syncs: list[dict] = []
        key_events: list[dict] = []
        inserted_texts: list[str] = []

        def fake_cdp(method: str, params: dict | None = None):
            params = params or {}
            if method == "DOM.getContentQuads":
                return {"quads": [[10, 10, 90, 10, 90, 34, 10, 34]]}
            if method == "DOM.getDocument":
                return _duplicate_inputs_doc(second_value=state["inst_input_2"])
            if method == "Input.dispatchKeyEvent":
                key_events.append(params)
                if params.get("key") == "Backspace" and state["inst_input_2"]:
                    state["inst_input_2"] = state["inst_input_2"][:-1]
                return {}
            if method == "Input.insertText":
                txt = str(params.get("text", ""))
                inserted_texts.append(txt)
                state["inst_input_2"] += txt
                return {}
            if method == "KovaDev.setControlTransientState":
                transient_syncs.append(params)
                state[params["stableKey"]] = params["textValue"]
                return {"ok": True}
            if method == "KovaDev.getLastInputReceipt":
                return {"frame_id": 12, "action_delivered": "dispatched"}
            return {}

        self.session._cdp_call.side_effect = fake_cdp
        self.session.click = Mock(return_value={"frame_id": 11})

        # 1) Clear existing text ("old") on the 2nd duplicate textbox (bid=7) with text=""
        self.session.fill("", backend_node_id=7, clear_first=True)
        self.session.click.assert_called_once_with(backend_node_id=7)
        self.assertEqual(len(key_events), 3)
        self.assertTrue(all(ev["key"] == "Backspace" for ev in key_events))
        self.assertEqual(inserted_texts, [])
        self.assertEqual(transient_syncs, [{"stableKey": "inst_input_2", "textValue": ""}])
        self.assertEqual(state["inst_input_2"], "")
        self.assertEqual(state["inst_input_1"], "keep")

        # 2) Seed new existing text ("abc"), then replace via fill("updated", ...) and verify post-refresh identity/value
        state["inst_input_2"] = "abc"
        key_events.clear()
        inserted_texts.clear()
        transient_syncs.clear()
        self.session.click.reset_mock()

        self.session.fill("updated", role="textbox", name="Search", backend_node_id=7, clear_first=True)
        self.session.click.assert_called_once_with(backend_node_id=7)
        self.assertEqual(len(key_events), 3)
        self.assertEqual(inserted_texts, ["updated"])
        self.assertEqual(transient_syncs, [{"stableKey": "inst_input_2", "textValue": "updated"}])

        # Verify refreshed tree resolves exact instance_id & replaced value for bid=7 while bid=5 is untouched
        refreshed_second = self.session._resolve_widget(role="textbox", name="Search", backend_node_id=7)
        refreshed_first = self.session._resolve_widget(role="textbox", name="Search", backend_node_id=5)
        self.assertEqual(refreshed_second.instance_id, "inst_input_2")
        self.assertEqual(refreshed_second.value, "updated")
        self.assertEqual(refreshed_first.instance_id, "inst_input_1")
        self.assertEqual(refreshed_first.value, "keep")

    def test_fill_unicode_clears_and_replaces_without_byte_truncation(self):
        state = {"inst_unicode": "你好"}
        key_events = []
        inserted_texts = []
        transient_syncs = []

        def fake_cdp(method, params=None):
            params = params or {}
            if method == "DOM.getContentQuads":
                return {"quads": [[0, 0, 100, 0, 100, 30, 0, 30]]}
            if method == "DOM.getDocument":
                return {
                    "root": {
                        "backendNodeId": 1,
                        "attributes": ["data-kova-role", "root", "data-kova-name", "Root"],
                        "children": [
                            {
                                "backendNodeId": 9,
                                "nodeValue": state["inst_unicode"],
                                "attributes": [
                                    "data-kova-role", "textbox",
                                    "data-kova-name", "Search",
                                    "data-kova-instance-id", "inst_unicode",
                                    "data-kova-template-id", "tpl_input",
                                ],
                            }
                        ],
                    }
                }
            if method == "Input.dispatchKeyEvent":
                key_events.append(params)
                if params.get("key") == "Backspace" and state["inst_unicode"]:
                    state["inst_unicode"] = state["inst_unicode"][:-1]
                return {}
            if method == "Input.insertText":
                inserted_texts.append(params["text"])
                state["inst_unicode"] += params["text"]
                return {}
            if method == "KovaDev.setControlTransientState":
                transient_syncs.append(params)
                state[params["stableKey"]] = params["textValue"]
                return {"ok": True}
            if method == "KovaDev.getLastInputReceipt":
                return {"frame_id": 51, "action_delivered": "dispatched"}
            raise AssertionError(f"unexpected method: {method}")

        self.session._cdp_call.side_effect = fake_cdp
        self.session.click = Mock(return_value={"frame_id": 50})

        self.session.fill("", role="textbox", name="Search", backend_node_id=9, clear_first=True)
        self.assertEqual(len(key_events), 2)
        self.assertEqual(inserted_texts, [])
        self.assertEqual(state["inst_unicode"], "")
        self.assertEqual(transient_syncs, [{"stableKey": "inst_unicode", "textValue": ""}])

        state["inst_unicode"] = "你好"
        key_events.clear()
        inserted_texts.clear()
        transient_syncs.clear()

        self.session.fill("世界", role="textbox", name="Search", backend_node_id=9, clear_first=True)
        self.assertEqual(len(key_events), 2)
        self.assertEqual(inserted_texts, ["世界"])
        self.assertEqual(state["inst_unicode"], "世界")
        self.assertEqual(transient_syncs, [{"stableKey": "inst_unicode", "textValue": "世界"}])

    def test_fill_rejects_clearing_redacted_sensitive_field(self):
        dispatched = []

        def fake_cdp(method, params=None):
            params = params or {}
            if method == "DOM.getContentQuads":
                return {"quads": [[0, 0, 100, 0, 100, 30, 0, 30]]}
            if method == "DOM.getDocument":
                return {
                    "root": {
                        "backendNodeId": 1,
                        "attributes": ["data-kova-role", "root", "data-kova-name", "Root"],
                        "children": [
                            {
                                "backendNodeId": 11,
                                "nodeValue": "[REDACTED]",
                                "attributes": [
                                    "data-kova-role", "textbox",
                                    "data-kova-name", "PasswordInput",
                                    "data-kova-instance-id", "inst_secret",
                                    "data-kova-template-id", "tpl_secret",
                                    "data-kova-redacted", "true",
                                ],
                            }
                        ],
                    }
                }
            dispatched.append((method, params))
            return {"frame_id": 60, "action_delivered": "dispatched"}

        self.session._cdp_call.side_effect = fake_cdp
        self.session.click = Mock(return_value={"frame_id": 59})

        for text in ("", "replacement_secret"):
            with self.assertRaises(loop.AgentLoopError) as err:
                self.session.fill(text, backend_node_id=11, clear_first=True)
            self.assertEqual(err.exception.failure_class, loop.FAILURE_UNSUPPORTED)
            self.assertIn("REDACTED_FIELD_CLEAR_UNSUPPORTED", str(err.exception))

        self.session.click.assert_not_called()
        self.assertEqual(dispatched, [])
        self.assertEqual(self.session.action_log, [])

    def test_fill_append_clear_first_false_syncs_actual_value_for_f5_refresh(self):
        state = {"inst_input_1": "keep", "inst_input_2": "hello"}
        transient_table = {"inst_input_1": "keep", "inst_input_2": "hello"}
        transient_syncs: list[dict] = []
        key_events: list[dict] = []
        inserted_texts: list[str] = []

        def fake_cdp(method: str, params: dict | None = None):
            params = params or {}
            if method == "DOM.getContentQuads":
                return {"quads": [[10, 10, 90, 10, 90, 34, 10, 34]]}
            if method == "DOM.getDocument":
                return _duplicate_inputs_doc(second_value=state["inst_input_2"])
            if method == "Input.dispatchKeyEvent":
                key_events.append(params)
                return {}
            if method == "Input.insertText":
                txt = str(params.get("text", ""))
                inserted_texts.append(txt)
                state["inst_input_2"] += txt
                return {}
            if method == "KovaDev.setControlTransientState":
                transient_syncs.append(params)
                transient_table[params["stableKey"]] = params["textValue"]
                state[params["stableKey"]] = params["textValue"]
                return {"ok": True}
            if method == "KovaDev.getLastInputReceipt":
                return {"frame_id": 22, "action_delivered": "dispatched"}
            raise AssertionError(f"unexpected method: {method}")

        self.session._cdp_call.side_effect = fake_cdp
        self.session.click = Mock(return_value={"frame_id": 21})

        self.session.fill(" world", backend_node_id=7, clear_first=False)
        self.assertEqual(key_events, [])
        self.assertEqual(inserted_texts, [" world"])
        self.assertEqual(
            transient_syncs,
            [{"stableKey": "inst_input_2", "textValue": "hello world"}],
        )
        # Simulating F5 incremental refresh restoring from transient control table keeps full input
        state["inst_input_2"] = transient_table["inst_input_2"]
        refreshed = self.session._resolve_widget(backend_node_id=7)
        self.assertEqual(refreshed.value, "hello world")

    def test_fill_empty_clear_first_false_preserves_existing_host_text(self):
        state = {"inst_input_1": "keep", "inst_input_2": "existing_text"}
        transient_syncs: list[dict] = []
        key_events: list[dict] = []
        inserted_texts: list[str] = []

        def fake_cdp(method: str, params: dict | None = None):
            params = params or {}
            if method == "DOM.getContentQuads":
                return {"quads": [[10, 10, 90, 10, 90, 34, 10, 34]]}
            if method == "DOM.getDocument":
                return _duplicate_inputs_doc(second_value=state["inst_input_2"])
            if method == "Input.dispatchKeyEvent":
                key_events.append(params)
                return {}
            if method == "Input.insertText":
                inserted_texts.append(str(params.get("text", "")))
                return {}
            if method == "KovaDev.setControlTransientState":
                transient_syncs.append(params)
                state[params["stableKey"]] = params["textValue"]
                return {"ok": True}
            if method == "KovaDev.getLastInputReceipt":
                return {"frame_id": 24, "action_delivered": "dispatched"}
            raise AssertionError(f"unexpected method: {method}")

        self.session._cdp_call.side_effect = fake_cdp
        self.session.click = Mock(return_value={"frame_id": 23})

        self.session.fill("", backend_node_id=7, clear_first=False)
        self.assertEqual(key_events, [])
        self.assertEqual(inserted_texts, [])
        self.assertEqual(transient_syncs, [])
        self.assertEqual(state["inst_input_2"], "existing_text")

    def test_fill_append_redacted_field_does_not_overwrite_with_redacted_placeholder(self):
        transient_syncs: list[dict] = []
        inserted_texts: list[str] = []

        def fake_cdp(method: str, params: dict | None = None):
            params = params or {}
            if method == "DOM.getContentQuads":
                return {"quads": [[0, 0, 100, 0, 100, 30, 0, 30]]}
            if method == "DOM.getDocument":
                return {
                    "root": {
                        "backendNodeId": 1,
                        "children": [
                            {
                                "backendNodeId": 11,
                                "nodeValue": "[REDACTED]",
                                "attributes": [
                                    "data-kova-role", "textbox",
                                    "data-kova-name", "PasswordInput",
                                    "data-kova-instance-id", "inst_secret",
                                    "data-kova-template-id", "tpl_secret",
                                    "data-kova-redacted", "true",
                                ],
                            }
                        ],
                    }
                }
            if method == "Input.insertText":
                inserted_texts.append(str(params.get("text", "")))
                return {}
            if method == "KovaDev.setControlTransientState":
                transient_syncs.append(params)
                return {"ok": True}
            if method == "KovaDev.getLastInputReceipt":
                return {"frame_id": 62, "action_delivered": "dispatched"}
            raise AssertionError(f"unexpected method: {method}")

        self.session._cdp_call.side_effect = fake_cdp
        self.session.click = Mock(return_value={"frame_id": 61})

        self.session.fill("suffix", backend_node_id=11, clear_first=False)
        self.assertEqual(inserted_texts, ["suffix"])
        self.assertEqual(transient_syncs, [])

    def test_scroll_action_record_uses_resolved_widget_without_unset_sentinel(self):
        scroll_doc = {
            "root": {
                "backendNodeId": 1,
                "children": [
                    {
                        "backendNodeId": 15,
                        "nodeValue": "",
                        "attributes": [
                            "data-kova-role", "list",
                            "data-kova-name", "DevScrollList",
                            "data-kova-instance-id", "inst_scroll_0",
                            "data-kova-template-id", "tpl_scroll",
                        ],
                    }
                ],
            }
        }
        resolved_widget = loop.WidgetMatch(
            backend_node_id=15,
            role="list",
            name="DevScrollList",
            instance_id="inst_scroll_0",
            template_id="tpl_scroll",
            value="",
        )
        self.session.http_base = "http://127.0.0.1:9999"
        self.session.client = Mock()
        self.session.client.locate_widgets.return_value = [resolved_widget]

        def fake_cdp(method: str, params: dict | None = None):
            if method == "DOM.getContentQuads":
                return {"quads": [[0, 0, 200, 0, 200, 120, 0, 120]]}
            if method == "DOM.getDocument":
                return scroll_doc
            if method == "Input.dispatchMouseEvent":
                return {}
            if method == "KovaDev.getLastInputReceipt":
                return {"frame_id": 30, "action_delivered": "dispatched"}
            if method == "KovaDev.setControlTransientState":
                return {"ok": True}
            raise AssertionError(f"unexpected method: {method}")

        self.session._cdp_call.side_effect = fake_cdp

        with patch.object(loop, "http_json", return_value=(200, {"scroll_y": 48.0})):
            # 1) Default scroll() where role and name are _UNSET
            self.session.scroll(48.0)
            # 2) scroll() by backend_node_id where role and name are _UNSET
            self.session.scroll(24.0, backend_node_id=15)

        self.assertEqual(len(self.session.action_log), 2)
        for rec in self.session.action_log:
            self.assertEqual(rec.action_kind, "scroll")
            self.assertEqual(rec.selector_or_target, "role=list,name=DevScrollList,bid=15")
            self.assertNotIn("object object at", rec.selector_or_target)
            self.assertNotIn(str(loop._UNSET), rec.selector_or_target)

    def test_click_latency_record_uses_single_coherent_status_barrier(self):
        def fake_cdp(method: str, params: dict | None = None):
            if method == "DOM.getContentQuads":
                return {"quads": [[10, 10, 90, 10, 90, 34, 10, 34]]}
            if method == "DOM.getDocument":
                return _duplicate_inputs_doc(second_value="old")
            if method == "Input.dispatchMouseEvent":
                return {}
            if method == "KovaDev.getLastInputReceipt":
                return {"frame_id": 41, "action_delivered": "dispatched"}
            raise AssertionError(f"unexpected method: {method}")

        self.session._cdp_call.side_effect = fake_cdp
        self.session.status = Mock(
            side_effect=[
                {
                    "ok": True,
                    "active_build_identity": "bld_barrier_1",
                    "code_epoch": 3,
                    "frame_id": 42,
                },
                {
                    "ok": True,
                    "active_build_identity": "bld_barrier_2",
                    "code_epoch": 4,
                    "frame_id": 99,
                },
            ]
        )

        self.session.click(backend_node_id=7)

        self.session.status.assert_called_once()
        self.assertEqual(len(self.session.latency_log), 1)
        lat = self.session.latency_log[0]
        self.assertEqual(lat.build_identity, "bld_barrier_1")
        self.assertEqual(lat.code_epoch, 3)
        self.assertEqual(lat.frame_id, 42)
        self.assertEqual(len(self.session.action_log), 1)
        self.assertEqual(self.session.action_log[0].frame_id_after, 41)

    def test_layout_error(self):
        doc = {"root": {"backendNodeId": 7, "attributes": ["data-kova-instance-id", "a"]}}
        for failure_cls, msg in (
            (loop.FAILURE_STALE_TARGET, "STALE_TARGET_OR_SESSION"),
            (loop.FAILURE_CAPTURE, "CAPTURE_BACKEND_FAILED: texture lost"),
            (loop.FAILURE_STALE_TARGET, "COORDINATE_OUT_OF_CLIP: scrolled"),
        ):
            self.session._cdp_call.side_effect = [doc, loop.AgentLoopError(failure_cls, msg)]
            if msg.startswith("COORDINATE_OUT_OF_CLIP:"):
                boxes = self.session.snapshot(include_full_tree=False, include_layout=True)["layout_boxes"]
                self.assertTrue(boxes["a"]["clipped_out_of_viewport"])
            else:
                with self.assertRaises(loop.AgentLoopError) as err:
                    self.session.snapshot(include_full_tree=False, include_layout=True)
                self.assertEqual(err.exception.failure_class, failure_cls)
                self.assertIn(msg, str(err.exception))

    def test_double_failure_and_unverified_cold_candidate(self):
        with patch.object(replay, "register_and_enter_fixture"), patch.object(replay, "BoundedReplayRunner") as runner:
            runner.return_value.execute_bundle.return_value = dict(
                verified=False, application_run_id="a", business_state={}, scroll=0,
                rgba_sha256="a", png_sha256="b")
            sess = Mock()
            sess.reload_or_restart.return_value = {"artifact_sha256": ""}
            result = replay.verify_dual_hot_and_clean(
                sess, Mock(), updated_source_revision="r", updated_build_identity="b", bundle=Mock())
            self.assertIn("cold_verification_failed", result["unexplained_regressions"])
            self.assertIn("hot_verification_failed", result["unexplained_regressions"])
            self.assertIn("cold_candidate_unverified", result["unexplained_regressions"])

    def test_missing_compiler_rejects_without_brace_fallback(self):
        builder = UiEditBatchBuildAdapter(Mock(), kova_bin=Path("missing/kova"))
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "main.kova"
            p.write_text("package app\nfn main() { let x = 1 }\n", encoding="utf-8")
            res = builder._compile_frozen_snapshot(Path(tmp), ["main.kova"])
            self.assertFalse(res.ok)
            self.assertEqual(res.verification_stage, "unavailable")
            self.assertIn("KOVA_BIN unavailable", res.diagnostics)


if __name__ == "__main__":
    unittest.main()

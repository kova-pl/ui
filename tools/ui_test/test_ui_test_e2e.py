#!/usr/bin/env python3
"""KOV-1733 E2E verification suite covering all 3 delivery stages:
  Stage 1: `@ui_test` discovery, `t.mount(...)`, semantic locators (role/name, stable_key,
           VirtualAX, missing/ambiguous diagnostics), capture provenance honesty & parallel isolation.
  Stage 2: `t.launch(...)` unified dataflow (`UI -> MutationIntent -> Driver -> Result Store ->
           SnapshotSignal -> UI`) on DBX DataGrid consumer (SQLite + ControllableDriver),
           draft-vs-commit conflict verification, `report.md` + `assets/*.png` + `EvidenceBundle`
           reuse + failure evidence preservation.
  Stage 3: Fixed `UiClock` time-stepped MP4 export (`ffmpeg` + `ffprobe` duration/frame check)
           linked in `report.md` and embedded in `report.html`.
"""

from __future__ import annotations

import dataclasses
import json
import pathlib
import sqlite3
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.ui_dev_session.evidence_bundle import verify_and_load_evidence_bundle
from tools.ui_test.dbx_consumer import (
    ControllableDbxDriver,
    CounterListFixtureComponent,
    DbxDataGridApp,
    TestDataProvider,
    launch_dbx_app,
)
from tools.ui_test.discovery import (
    discover_kova_ui_tests,
    discover_python_ui_tests,
    ui_test,
    verify_mod_kova_uitest_wiring,
)
from tools.ui_test.harness import (
    CaptureHonestyError,
    CaptureKind,
    LocatorError,
    NativeIslandHole,
    SemanticLocator,
    UiTestContext,
    ViewportSpec,
)
from tools.ui_test.report import verify_mp4_with_ffprobe
from tools.ui_test.runner import run_discovered_suite, run_ui_test


class Kov1733UiTestE2E(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="kov1733_e2e_")
        self.out_root = pathlib.Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    # ------------------------------------------------------------------
    # Stage 1: Discovery, t.mount(...), Semantic Locators & Isolation
    # ------------------------------------------------------------------

    def test_stage1_discovery_and_mod_kova_wiring(self) -> None:
        kova_tests = discover_kova_ui_tests(REPO_ROOT / "tests" / "ui_test")
        names = [t.name for t in kova_tests]
        self.assertIn("test_mount_counter_semantic_locator_and_diagnostics", names)
        self.assertIn("test_dbx_datagrid_edit_save_commit_and_report", names)
        self.assertIn("test_dbx_datagrid_conflict_draft_cannot_mask_commit_failure", names)

        wiring = verify_mod_kova_uitest_wiring(REPO_ROOT)
        self.assertTrue(wiring["ok"], f"mod.kova uitests wiring failed: {wiring}")
        self.assertTrue(wiring["has_uitests_option"])
        self.assertEqual(wiring["missing_files"], [])

        @ui_test(kind="component", tags=("stage1",))
        def sample_case(t: UiTestContext) -> None:
            _ = t

        py_found = discover_python_ui_tests({"sample_case": sample_case, "helper": lambda: None})
        self.assertEqual([t.name for t in py_found], ["sample_case"])
        self.assertEqual(py_found[0].kind, "component")
        self.assertEqual(py_found[0].tags, ("stage1",))

    def test_stage1_mount_dataprovider_semantic_locators_and_diagnostics(self) -> None:
        provider = TestDataProvider([{"id": "a", "label": "Alpha"}])

        @ui_test(kind="component")
        def fixture_case(t: UiTestContext) -> None:
            t.mount(
                CounterListFixtureComponent,
                props={"initial_count": 3},
                data_provider=provider,
                viewport=ViewportSpec(width=640, height=400),
            )
            # Push a second batch through the public TestDataProvider
            provider.push_batch([{"id": "b", "label": "Beta"}])
            t.wait_for_frame_barrier()

            # 1. Unique role/name locator
            t.click(SemanticLocator.by_role("button", "Increment"))
            t.assert_node_value(SemanticLocator.by_virtual_ax("status", "counter.value"), "4")

            # 2. Ambiguous role/name locator ("Delete" exists on both row a and row b)
            with self.assertRaises(LocatorError) as amb_ctx:
                t.locate(SemanticLocator.by_role("button", "Delete"))
            self.assertEqual(amb_ctx.exception.code, "LOCATOR_AMBIGUOUS")
            self.assertEqual(amb_ctx.exception.details["match_count"], 2)

            # 3. Missing locator returns diagnostic LOCATOR_MISSING with available nodes
            with self.assertRaises(LocatorError) as miss_ctx:
                t.locate(SemanticLocator.by_role("button", "DoesNotExist"))
            self.assertEqual(miss_ctx.exception.code, "LOCATOR_MISSING")
            self.assertGreater(miss_ctx.exception.details["total_nodes"], 0)

            # 4. Disambiguate repeated elements via stable_key & VirtualAX
            t.click(SemanticLocator.by_virtual_ax("button", "item:b:delete"))
            # After deleting item b, item b cell must be missing while item a remains
            with self.assertRaises(LocatorError) as gone_ctx:
                t.locate(SemanticLocator.by_key("item:b"))
            self.assertEqual(gone_ctx.exception.code, "LOCATOR_MISSING")
            t.assert_node_value(SemanticLocator.by_virtual_ax("gridcell", "item:a"), "Alpha")

            # 5. Incremental update through TestDataProvider updates mounted component
            provider.update_row("a", {"label": "Alpha-Updated"})
            t.wait_for_frame_barrier()
            t.assert_node_value(SemanticLocator.by_virtual_ax("gridcell", "item:a"), "Alpha-Updated")

            t.report.write_markdown("## Stage 1 Fixture\nVerified mount, DataProvider batches, and locator diagnostics.")
            t.report.capture_png("stage1_after_delete", "Counter fixture after stable_key delete and provider update")

        res = run_ui_test(fixture_case, output_root=self.out_root)
        self.assertTrue(res.passed, f"Stage 1 fixture failed: {res.error_message}")
        self.assertTrue(res.teardown["quiescent"])
        self.assertTrue(pathlib.Path(res.report_md).is_file())
        self.assertTrue(pathlib.Path(res.manifest_path).is_file())

    def test_stage1_parallel_run_isolation_and_teardown_drain(self) -> None:
        def _make_isolated_case(case_idx: int):
            @ui_test(name=f"isolated_worker_{case_idx}")
            def _case(t: UiTestContext) -> None:
                t.mount(
                    CounterListFixtureComponent,
                    props={"initial_count": case_idx * 10},
                    viewport=ViewportSpec(width=480, height=320),
                )
                for _ in range(case_idx + 1):
                    t.click(SemanticLocator.by_role("button", "Increment"))
                # Schedule a delayed task that will remain pending at test exit so teardown must cancel & drain it
                t.click(SemanticLocator.by_role("button", "Schedule Delayed Bump"))
                expected = str(case_idx * 10 + case_idx + 1)
                t.assert_node_value(SemanticLocator.by_virtual_ax("status", "counter.value"), expected)
                t.report.capture_png(f"worker_{case_idx}", f"Worker {case_idx} final state")

            return _case

        suite_ns = {f"case_{i}": _make_isolated_case(i) for i in range(4)}
        results = run_discovered_suite(suite_ns, output_root=self.out_root, max_workers=4)
        self.assertEqual(len(results), 4)
        run_ids = set()
        out_dirs = set()
        for r in results:
            self.assertTrue(r.passed, f"{r.test_name} failed: {r.error_message}")
            run_ids.add(r.run_id)
            out_dirs.add(r.output_dir)
            # Teardown must have cancelled the pending delayed timer/task and left the clock quiescent
            self.assertTrue(r.teardown["quiescent"])
            self.assertGreaterEqual(r.teardown["cancelled_tasks"], 1)
            self.assertGreaterEqual(r.teardown["cancelled_timers"], 1)
        self.assertEqual(len(run_ids), 4)
        self.assertEqual(len(out_dirs), 4)

    def test_stage1_capture_provenance_honesty(self) -> None:
        # 1. SimSemanticOnly forbids PNG pixel capture
        @ui_test(name="semantic_only_guard")
        def sem_case(t: UiTestContext) -> None:
            t.mount(
                CounterListFixtureComponent,
                props={"initial_count": 1},
                capture_kind=CaptureKind.SIM_SEMANTIC_ONLY,
            )
            t.assert_node_value(SemanticLocator.by_virtual_ax("status", "counter.value"), "1")
            with self.assertRaises(CaptureHonestyError) as err_ctx:
                t.report.capture_png("should_fail", "Semantic only cannot export pixels")
            self.assertEqual(err_ctx.exception.code, "SEMANTIC_ONLY_HAS_NO_PIXELS")

        res_sem = run_ui_test(sem_case, output_root=self.out_root, capture_kind=CaptureKind.SIM_SEMANTIC_ONLY)
        self.assertTrue(res_sem.passed, res_sem.error_message)

        # 2. Hybrid host with unrendered native island fails when complete frame is required,
        #    and records the unrendered region when partial capture is explicitly permitted.
        hole = NativeIslandHole(
            node_id="native.webview.1",
            native_class="WKWebView",
            bounds=(40, 120, 200, 120),
            composited_by_host=False,
        )

        @ui_test(name="hybrid_unrendered_island_guard")
        def hybrid_case(t: UiTestContext) -> None:
            t.mount(
                CounterListFixtureComponent,
                props={"initial_count": 2, "native_islands": [hole]},
                require_complete_frame=False,
            )
            # Requiring complete frame must fail with honest error
            with self.assertRaises(CaptureHonestyError) as hole_err:
                t.report.capture_png("must_reject_incomplete", "Complete frame required", require_complete_frame=True)
            self.assertEqual(hole_err.exception.code, "UNRENDERED_NATIVE_ISLANDS_FORBID_COMPLETE_FRAME")

            # Allowing partial frame succeeds AND explicitly records the unrendered native island
            meta = t.report.capture_png("partial_with_hole", "Hybrid capture with unrendered island", require_complete_frame=False)
            self.assertEqual(len(meta["unrendered_native_islands"]), 1)
            self.assertEqual(meta["unrendered_native_islands"][0]["node_id"], "native.webview.1")

        res_hyb = run_ui_test(hybrid_case, output_root=self.out_root, require_complete_frame=False)
        self.assertTrue(res_hyb.passed, res_hyb.error_message)

    # ------------------------------------------------------------------
    # Stage 2: t.launch(...), Unified Dataflow, DBX DataGrid, Conflict & Report
    # ------------------------------------------------------------------

    def test_stage2_dbx_launch_sqlite_edit_save_and_report(self) -> None:
        @ui_test(name="dbx_sqlite_edit_save_happy_path", kind="app")
        def dbx_happy(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            t.report.write_markdown("## DBX DataGrid Edit + Save (SQLite)")
            t.report.capture_png("01_initial_grid", "Initial DBX DataGrid loaded from temporary SQLite")

            cell_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")
            status_loc = SemanticLocator.by_role("status", "Save Status")

            # Edit cell -> local draft updates immediately before commit
            t.fill(cell_loc, "4200")
            t.assert_node_value(cell_loc, "4200", label="draft_cell_text_visible")
            t.report.capture_png("02_draft_edited", "Cell row:1:col:amount edited to draft value 4200")

            # Click Save -> emits MutationIntent through real UI event routing
            save_res = t.click(save_loc)
            op_id = save_res["op_ids"][0]
            frame_before_commit = t.frame_id

            # Advance deterministic UiClock so SQLite driver commits and publishes to SnapshotSignal
            t.clock.advance(120)
            receipt = app.receipts_by_op[op_id]
            t.mutation_receipts.append(dataclasses.asdict(receipt))

            # Verify (1) commit receipt bound to op_id, (2) UI consumed version via SnapshotSignal, (3) frame barrier
            t.assert_true(receipt.status == "Committed", "mutation_receipt_committed", details=dataclasses.asdict(receipt))
            t.assert_true(receipt.data_version == 2, "data_version_incremented")
            t.assert_true(app.ui_consumed_version >= receipt.data_version, "ui_consumed_committed_version")
            t.assert_node_value(status_loc, f"Saved op#{op_id} v2")

            frame_after = t.report.capture_png("03_committed", "After SQLite commit and SnapshotSignal UI update")
            t.assert_true(frame_after["frame_id"] > frame_before_commit, "frame_barrier_advanced_after_commit")

            # Verify temporary SQLite file actually persisted the mutation
            db_path = t.workspace_dir / "dbx_test.sqlite3"
            conn = sqlite3.connect(str(db_path))
            try:
                val, ver = conn.execute("SELECT amount, version FROM grid_rows WHERE id = 1").fetchone()
            finally:
                conn.close()
            t.assert_true(val == "4200" and ver == 2, "sqlite_persisted_row", details={"val": val, "ver": ver})

        res = run_ui_test(dbx_happy, output_root=self.out_root)
        self.assertTrue(res.passed, f"DBX SQLite happy path failed: {res.error_message}")
        self.assertTrue(res.teardown["quiescent"])

        # Verify generated report.md, report.html, assets/*.png, evidence-manifest.json, and EvidenceBundle
        out_dir = pathlib.Path(res.output_dir)
        md_text = (out_dir / "report.md").read_text(encoding="utf-8")
        self.assertIn("assets/01_initial_grid.png", md_text)
        self.assertIn("assets/02_draft_edited.png", md_text)
        self.assertIn("assets/03_committed.png", md_text)

        manifest = json.loads((out_dir / "evidence-manifest.json").read_text(encoding="utf-8"))
        self.assertTrue(manifest["passed"])
        self.assertEqual(len(manifest["png_assets"]), 3)
        self.assertEqual(len(manifest["mutation_receipts"]), 1)
        self.assertEqual(manifest["mutation_receipts"][0]["status"], "Committed")
        self.assertTrue(manifest["evidence_bundle"]["verified_valid"])
        self.assertTrue(manifest["evidence_bundle"]["verified_passed"])

        # Independently verify the sealed EvidenceBundle with KOV-628 verifier
        bundle_dir = out_dir / "evidence_bundles" / manifest["evidence_bundle"]["bundle_id"]
        verified = verify_and_load_evidence_bundle(bundle_dir)
        self.assertTrue(verified["valid"])
        self.assertTrue(verified["passed"])

    def test_stage2_dbx_conflict_draft_cannot_mask_commit_failure_and_preserves_evidence(self) -> None:
        driver = ControllableDbxDriver(
            initial_rows=[
                {"id": 1, "name": "orders_q1", "amount": "1200", "version": 1},
                {"id": 2, "name": "orders_q2", "amount": "2400", "version": 1},
            ],
            default_delay_ms=100,
            inject_conflict_for_row={1: ("5555", 3, "OPTIMISTIC_LOCK_VERSION_MISMATCH")},
        )

        @ui_test(name="dbx_conflict_draft_cannot_mask_failure", kind="app")
        def dbx_conflict(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, driver=driver, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            cell_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")
            conflict_loc = SemanticLocator.by_role("alert", "Conflict Banner")

            # Edit cell -> draft displays "9999"
            t.fill(cell_loc, "9999")
            t.assert_node_value(cell_loc, "9999")
            t.report.capture_png("01_before_conflict_save", "Draft value 9999 before Save")

            # Save -> ControllableDbxDriver injects optimistic lock conflict
            op_id = t.click(save_loc)["op_ids"][0]
            t.clock.advance(150)

            receipt = app.receipts_by_op[op_id]
            t.mutation_receipts.append(dataclasses.asdict(receipt))
            t.report.capture_png("02_conflict_preserved", "Draft 9999 still shown alongside Conflict Banner")

            # Verify draft text STILL displays "9999" in the cell AND conflict banner is visible
            t.assert_node_value(cell_loc, "9999", label="draft_text_still_visible_on_conflict")
            conflict_node = t.locate(conflict_loc)
            t.assert_true("OPTIMISTIC_LOCK_VERSION_MISMATCH" in conflict_node.value, "conflict_banner_preserved")
            t.assert_true(receipt.status == "Conflict", "conflict_receipt_preserved")

            # Now assert that op_id committed -> MUST FAIL because draft text cannot mask commit failure!
            t.assert_true(
                receipt.status == "Committed",
                f"op#{op_id} must commit (draft text cannot mask commit failure)",
                details=dataclasses.asdict(receipt),
            )

        res = run_ui_test(dbx_conflict, output_root=self.out_root)
        self.assertFalse(res.passed, "Conflict scenario MUST fail the commit assertion")
        self.assertIn("draft text cannot mask commit failure", res.error_message)
        self.assertTrue(res.teardown["quiescent"])

        # Crucial requirement: on failure, ALL already-collected PNGs, report.md, manifest & EvidenceBundle are preserved!
        out_dir = pathlib.Path(res.output_dir)
        self.assertTrue((out_dir / "report.md").is_file())
        self.assertTrue((out_dir / "assets" / "01_before_conflict_save.png").is_file())
        self.assertTrue((out_dir / "assets" / "02_conflict_preserved.png").is_file())

        manifest = json.loads((out_dir / "evidence-manifest.json").read_text(encoding="utf-8"))
        self.assertFalse(manifest["passed"])
        self.assertEqual(len(manifest["png_assets"]), 2)
        self.assertEqual(manifest["mutation_receipts"][0]["status"], "Conflict")
        self.assertEqual(manifest["evidence_bundle"]["verdict"], "failed_assertion")
        self.assertTrue(manifest["evidence_bundle"]["verified_valid"])
        self.assertFalse(manifest["evidence_bundle"]["verified_passed"])

    def test_stage2_dbx_cancellation_and_late_arrival_isolation(self) -> None:
        driver = ControllableDbxDriver(
            initial_rows=[{"id": 1, "name": "orders_q1", "amount": "1200", "version": 1}],
        )
        driver.manual_delivery = True

        @ui_test(name="dbx_cancel_and_late_arrival", kind="app")
        def cancel_late_case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, driver=driver, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            cell_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")
            cancel_loc = SemanticLocator.by_role("button", "Cancel Pending Save")

            # 1. Start op1 and cancel it before delivery
            t.fill(cell_loc, "2000")
            op1 = t.click(save_loc)["op_ids"][0]
            t.click(cancel_loc)
            t.assert_true(app.receipts_by_op[op1].status == "Cancelled", "op1_cancelled_receipt")

            # 2. Submit op2, then supersede with op3 before op2 delivers -> op2 becomes LateDropped
            t.fill(cell_loc, "3000")
            op2 = t.click(save_loc)["op_ids"][0]
            t.fill(cell_loc, "3500")
            op3 = t.click(save_loc)["op_ids"][0]

            # Deliver op3 first (succeeds), then deliver stale op2 (must be LateDropped without overwriting 3500)
            self.assertTrue(driver.deliver_pending(op3))
            self.assertTrue(driver.deliver_pending(op2))

            t.assert_true(app.receipts_by_op[op3].status == "Committed", "op3_committed")
            t.assert_true(app.receipts_by_op[op2].status == "LateDropped", "op2_late_dropped")
            t.assert_node_value(cell_loc, "3500", label="newer_committed_value_preserved")

        res = run_ui_test(cancel_late_case, output_root=self.out_root)
        self.assertTrue(res.passed, f"Cancel/late-arrival test failed: {res.error_message}")
        self.assertTrue(res.teardown["quiescent"])

    # ------------------------------------------------------------------
    # Stage 3: Fixed UiClock MP4 Export & Report Integration
    # ------------------------------------------------------------------

    def test_stage3_fixed_uiclock_mp4_export_and_report_integration(self) -> None:
        @ui_test(name="dbx_fixed_clock_mp4_report", kind="app")
        def mp4_case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, viewport=ViewportSpec(width=640, height=360))
            assert isinstance(app, DbxDataGridApp)

            cell_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")

            t.report.write_markdown("## Stage 3: Fixed UiClock MP4 Recording\nDeterministic 1000ms (10fps) DBX edit+save recording.")
            state: dict[str, int | None] = {"op_id": None}

            def _scripted_step(elapsed_ms: int, _now_ms: int) -> None:
                if elapsed_ms == 200:
                    t.fill(cell_loc, "8800")
                elif elapsed_ms == 400:
                    state["op_id"] = t.click(save_loc)["op_ids"][0]
                # SQLite driver commits at +100ms (elapsed_ms == 500), driven deterministically by clock.film!

            mp4_res = t.report.record_mp4(
                "dbx_edit_save_flow.mp4",
                "DBX DataGrid Edit & Save Flow (Fixed UiClock 10fps)",
                duration_ms=1000,
                step_ms=100,
                on_step=_scripted_step,
            )

            op_id = state["op_id"]
            t.assert_true(op_id is not None, "save_triggered_during_recording")
            assert op_id is not None
            receipt = app.receipts_by_op[op_id]
            t.mutation_receipts.append(dataclasses.asdict(receipt))
            t.assert_true(receipt.status == "Committed", "mp4_workflow_committed")
            t.assert_node_value(cell_loc, "8800", label="mp4_workflow_ui_updated")

            # Verify deterministic frame count & ffprobe playability/duration match
            t.assert_true(mp4_res.frame_count == 10, "mp4_frame_count_matches_script")
            t.assert_true(mp4_res.playable_verified, "mp4_ffprobe_playable_verified")
            t.assert_true(mp4_res.codec == "h264", "mp4_h264_codec")
            t.assert_true(
                mp4_res.probed_duration_sec is not None and abs(mp4_res.probed_duration_sec - 1.0) <= 0.05,
                "mp4_duration_matches_scripted_1000ms",
                details={"probed_duration_sec": mp4_res.probed_duration_sec},
            )

        res = run_ui_test(mp4_case, output_root=self.out_root)
        self.assertTrue(res.passed, f"Stage 3 MP4 test failed: {res.error_message}")
        self.assertTrue(res.teardown["quiescent"])

        out_dir = pathlib.Path(res.output_dir)
        mp4_path = out_dir / "assets" / "dbx_edit_save_flow.mp4"
        self.assertTrue(mp4_path.is_file())
        probe = verify_mp4_with_ffprobe(mp4_path)
        self.assertEqual(probe["verifier"], "ffprobe")
        self.assertTrue(probe["valid"])
        self.assertEqual(probe["codec"], "h264")
        self.assertEqual(probe["nb_frames"], 10)
        self.assertAlmostEqual(probe["duration_sec"], 1.0, delta=0.05)

        md_text = (out_dir / "report.md").read_text(encoding="utf-8")
        self.assertIn("assets/dbx_edit_save_flow.mp4", md_text)
        html_text = (out_dir / "report.html").read_text(encoding="utf-8")
        self.assertIn("<video", html_text)
        self.assertIn("assets/dbx_edit_save_flow.mp4", html_text)

        manifest = json.loads((out_dir / "evidence-manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(len(manifest["mp4_assets"]), 1)
        self.assertEqual(manifest["mp4_assets"][0]["frame_count"], 10)
        self.assertTrue(manifest["mp4_assets"][0]["playable_verified"])
        self.assertTrue(manifest["evidence_bundle"]["verified_valid"])
        self.assertTrue(manifest["evidence_bundle"]["verified_passed"])


if __name__ == "__main__":
    unittest.main(verbosity=2)

#!/usr/bin/env python3
"""Regression tests for DBX DataGrid row mutation serialization, concurrent draft safety,
conflict banner lifetime, and SQLite column allowlist enforcement.
"""

from __future__ import annotations

import pathlib
import sqlite3
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.ui_test.dbx_consumer import (
    ControllableDbxDriver,
    DbxDataGridApp,
    MutationIntent,
    SqliteDbxDriver,
    launch_dbx_app,
)
from tools.ui_test.harness import (
    SemanticLocator,
    UiTestClock,
    UiTestContext,
    ViewportSpec,
)
from tools.ui_test.discovery import ui_test
from tools.ui_test.runner import run_ui_test


class DbxRegressionsTest(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="dbx_regressions_")
        self.out_root = pathlib.Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_same_row_multi_column_save_serializes_without_self_conflict_sqlite(self) -> None:
        @ui_test(name="dbx_same_row_multi_col_sqlite", kind="app")
        def case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            name_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:name")
            amount_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")

            t.fill(name_loc, "orders_q1_revised")
            t.fill(amount_loc, "9500")

            op_ids = t.click(save_loc)["op_ids"]
            self.assertEqual(len(op_ids), 2)

            # Advance clock enough for two serialized 100ms SQLite commits
            t.clock.advance(250)

            r1 = app.receipts_by_op[op_ids[0]]
            r2 = app.receipts_by_op[op_ids[1]]
            self.assertEqual(r1.status, "Committed")
            self.assertEqual(r2.status, "Committed")
            self.assertEqual(r1.data_version, 2)
            self.assertEqual(r2.data_version, 3)

            self.assertEqual(app.draft_edits, {})
            self.assertEqual(app.conflict_cells, {})
            self.assertEqual(app.conflict_banner_text, "")
            t.assert_node_value(name_loc, "orders_q1_revised")
            t.assert_node_value(amount_loc, "9500")

            db_path = t.workspace_dir / "dbx_test.sqlite3"
            conn = sqlite3.connect(str(db_path))
            try:
                name_val, amount_val, ver = conn.execute(
                    "SELECT name, amount, version FROM grid_rows WHERE id = 1"
                ).fetchone()
            finally:
                conn.close()
            self.assertEqual((name_val, amount_val, ver), ("orders_q1_revised", "9500", 3))

        res = run_ui_test(case, output_root=self.out_root)
        self.assertTrue(res.passed, res.error_message)
        self.assertTrue(res.teardown["quiescent"])

    def test_same_row_multi_column_save_increments_expected_version_serially(self) -> None:
        driver = ControllableDbxDriver(
            initial_rows=[
                {"id": 1, "name": "orders_q1", "amount": "1200", "version": 1},
                {"id": 2, "name": "orders_q2", "amount": "2400", "version": 1},
            ],
        )
        driver.manual_delivery = True

        @ui_test(name="dbx_same_row_serial_expected_version", kind="app")
        def case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, driver=driver, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            name_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:name")
            amount_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")

            t.fill(name_loc, "orders_q1_v2")
            t.fill(amount_loc, "3600")
            op1, op2 = t.click(save_loc)["op_ids"]

            # Only the first column mutation for row 1 should be in-flight initially
            self.assertEqual(len(driver.submitted_intents), 1)
            self.assertEqual(driver.submitted_intents[0].op_id, op1)
            self.assertEqual(driver.submitted_intents[0].expected_version, 1)

            # Delivering op1 commits v2 and dispatches op2 with expected_version=2
            self.assertTrue(driver.deliver_pending(op1))
            self.assertEqual(app.receipts_by_op[op1].status, "Committed")
            self.assertEqual(len(driver.submitted_intents), 2)
            self.assertEqual(driver.submitted_intents[1].op_id, op2)
            self.assertEqual(driver.submitted_intents[1].expected_version, 2)

            # Delivering op2 commits v3 without self-conflict
            self.assertTrue(driver.deliver_pending(op2))
            self.assertEqual(app.receipts_by_op[op2].status, "Committed")
            self.assertEqual(app.receipts_by_op[op2].data_version, 3)
            self.assertEqual(app.draft_edits, {})
            self.assertEqual(app.conflict_cells, {})

        res = run_ui_test(case, output_root=self.out_root)
        self.assertTrue(res.passed, res.error_message)
        self.assertTrue(res.teardown["quiescent"])

    def test_edit_during_inflight_save_is_not_deleted_by_older_commit(self) -> None:
        driver = ControllableDbxDriver(
            initial_rows=[{"id": 1, "name": "orders_q1", "amount": "1200", "version": 1}],
        )
        driver.manual_delivery = True

        @ui_test(name="dbx_edit_during_inflight_preserves_newer_draft", kind="app")
        def case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, driver=driver, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            cell_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")

            # Submit initial edit "3000"
            t.fill(cell_loc, "3000")
            op1 = t.click(save_loc)["op_ids"][0]

            # User edits the same cell again to "4500" while op1 is still in-flight
            t.fill(cell_loc, "4500")
            self.assertTrue(driver.deliver_pending(op1))

            # op1 committed "3000", but newer draft "4500" must NOT be deleted
            self.assertEqual(app.receipts_by_op[op1].status, "Committed")
            self.assertEqual(app.draft_edits.get((1, "amount")), "4500")
            cell_node = t.locate(cell_loc)
            self.assertEqual(cell_node.value, "4500")
            self.assertTrue(cell_node.metadata["dirty"])
            self.assertEqual(cell_node.metadata["committed_value"], "3000")
            self.assertFalse(t.locate(save_loc).disabled)

            # Saving the newer draft commits "4500" at v3 and then clears the draft
            op2 = t.click(save_loc)["op_ids"][0]
            self.assertEqual(driver.submitted_intents[-1].expected_version, 2)
            self.assertTrue(driver.deliver_pending(op2))
            self.assertEqual(app.receipts_by_op[op2].status, "Committed")
            self.assertEqual(app.receipts_by_op[op2].data_version, 3)
            self.assertNotIn((1, "amount"), app.draft_edits)
            t.assert_node_value(cell_loc, "4500")

        res = run_ui_test(case, output_root=self.out_root)
        self.assertTrue(res.passed, res.error_message)
        self.assertTrue(res.teardown["quiescent"])

    def test_conflict_banner_only_clears_when_all_conflict_cells_resolved(self) -> None:
        driver = ControllableDbxDriver(
            initial_rows=[
                {"id": 1, "name": "orders_q1", "amount": "1200", "version": 1},
                {"id": 2, "name": "orders_q2", "amount": "2400", "version": 1},
            ],
            default_delay_ms=100,
            inject_conflict_for_row={1: ("5555", 3, "OPTIMISTIC_LOCK_VERSION_MISMATCH")},
        )

        @ui_test(name="dbx_conflict_banner_persists_until_empty", kind="app")
        def case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, driver=driver, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            row1_amount = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            row2_amount = SemanticLocator.by_virtual_ax("gridcell", "row:2:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")
            conflict_loc = SemanticLocator.by_role("alert", "Conflict Banner")

            # Trigger conflict on row 1
            t.fill(row1_amount, "9999")
            op1 = t.click(save_loc)["op_ids"][0]
            t.clock.advance(120)
            self.assertEqual(app.receipts_by_op[op1].status, "Conflict")
            self.assertIn((1, "amount"), app.conflict_cells)
            banner_after_conflict = t.locate(conflict_loc).value
            self.assertIn("OPTIMISTIC_LOCK_VERSION_MISMATCH", banner_after_conflict)

            # Commit an unrelated edit on row 2 -> row 1 conflict remains, banner MUST NOT clear
            t.fill(row2_amount, "2500")
            # Remove row 1 draft temporarily? Keep row 1 conflict injected, or drop row 1 draft?
            # Even if row 1 is also re-submitted or only row 2 is submitted, let's test pure row 2 commit:
            app.draft_edits.pop((1, "amount"), None)
            op2 = t.click(save_loc)["op_ids"][0]
            t.clock.advance(120)
            self.assertEqual(app.receipts_by_op[op2].status, "Committed")
            self.assertIn((1, "amount"), app.conflict_cells)
            self.assertEqual(t.locate(conflict_loc).value, banner_after_conflict)

            # Now resolve row 1 conflict -> conflict_cells becomes empty, banner MUST clear
            driver.inject_conflict_for_row.clear()
            t.fill(row1_amount, "6000")
            op3 = t.click(save_loc)["op_ids"][0]
            t.clock.advance(120)
            self.assertEqual(app.receipts_by_op[op3].status, "Committed")
            self.assertEqual(app.conflict_cells, {})
            self.assertEqual(t.locate(conflict_loc).value, "")

        res = run_ui_test(case, output_root=self.out_root)
        self.assertTrue(res.passed, res.error_message)
        self.assertTrue(res.teardown["quiescent"])

    def test_same_row_conflict_cancels_queued_sibling_and_preserves_draft(self) -> None:
        driver = ControllableDbxDriver(
            initial_rows=[{"id": 1, "name": "orders_q1", "amount": "1200", "version": 1}],
            inject_conflict_for_row={1: ("server_val", 5, "OPTIMISTIC_LOCK_VERSION_MISMATCH")},
        )
        driver.manual_delivery = True

        @ui_test(name="dbx_same_row_conflict_cancels_queued_sibling", kind="app")
        def case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, driver=driver, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            name_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:name")
            amount_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")

            t.fill(name_loc, "local_name")
            t.fill(amount_loc, "7777")
            op1, op2 = t.click(save_loc)["op_ids"]

            self.assertTrue(driver.deliver_pending(op1))
            self.assertEqual(app.receipts_by_op[op1].status, "Conflict")
            self.assertEqual(app.receipts_by_op[op2].status, "Cancelled")
            self.assertEqual(app.receipts_by_op[op2].conflict_reason, "PRECEDING_ROW_MUTATION_CONFLICT")
            self.assertEqual(app.draft_edits.get((1, "name")), "local_name")
            self.assertEqual(app.draft_edits.get((1, "amount")), "7777")

        res = run_ui_test(case, output_root=self.out_root)
        self.assertTrue(res.passed, res.error_message)
        self.assertTrue(res.teardown["quiescent"])

    def test_sqlite_driver_rejects_disallowed_and_malicious_columns(self) -> None:
        db_path = self.out_root / "malicious_col.sqlite3"
        driver = SqliteDbxDriver(
            db_path,
            [{"id": 1, "name": "orders_q1", "amount": "1200", "version": 1}],
        )
        clock = UiTestClock()
        receipts = []
        malicious_columns = [
            "version",
            "id",
            "",
            "amount; DROP TABLE grid_rows; --",
            "name = 'pwned', amount",
            "amount, version",
        ]
        try:
            for idx, bad_col in enumerate(malicious_columns, start=1):
                intent = MutationIntent(
                    op_id=idx,
                    row_id=1,
                    column=bad_col,
                    expected_version=1,
                    new_value="9999",
                )
                with self.assertRaises(ValueError, msg=f"Column {bad_col!r} should be rejected"):
                    driver.submit_mutation(intent, clock, receipts.append)

            # No timers should have been scheduled and no callbacks fired
            clock.advance(500)
            self.assertEqual(receipts, [])
            self.assertEqual(
                driver.load_rows(),
                [{"id": 1, "name": "orders_q1", "amount": "1200", "version": 1}],
            )
        finally:
            driver.close()


    def test_same_cell_edit_and_save_while_inflight_rebases_without_self_conflict_sqlite(self) -> None:
        @ui_test(name="dbx_same_cell_inflight_resave_sqlite", kind="app")
        def case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            amount_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")

            t.fill(amount_loc, "3000")
            op1 = t.click(save_loc)["op_ids"][0]

            # While op1 is still in-flight (SQLite timer is 100ms), edit same cell and click Save again
            t.clock.advance(50)
            t.fill(amount_loc, "4500")
            op2_ids = t.click(save_loc)["op_ids"]
            self.assertEqual(len(op2_ids), 1)
            op2 = op2_ids[0]

            # Advance past op1 commit (t=100) and rebased op2 commit (t=200)
            t.clock.advance(250)

            self.assertEqual(app.receipts_by_op[op1].status, "LateDropped")
            self.assertEqual(app.receipts_by_op[op1].conflict_reason, f"SUPERSEDED_BY_OP_{op2}")
            self.assertEqual(app.receipts_by_op[op2].status, "Committed")
            self.assertEqual(app.receipts_by_op[op2].data_version, 3)
            self.assertEqual(app.draft_edits, {})
            self.assertEqual(app.conflict_cells, {})
            self.assertEqual(app.conflict_banner_text, "")
            t.assert_node_value(amount_loc, "4500")

            db_path = t.workspace_dir / "dbx_test.sqlite3"
            conn = sqlite3.connect(str(db_path))
            try:
                amount_val, ver = conn.execute(
                    "SELECT amount, version FROM grid_rows WHERE id = 1"
                ).fetchone()
            finally:
                conn.close()
            self.assertEqual((amount_val, ver), ("4500", 3))

        res = run_ui_test(case, output_root=self.out_root)
        self.assertTrue(res.passed, res.error_message)
        self.assertTrue(res.teardown["quiescent"])

    def test_sibling_column_edit_and_save_while_inflight_skips_unchanged_and_serializes_sqlite(self) -> None:
        @ui_test(name="dbx_sibling_col_inflight_save_sqlite", kind="app")
        def case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            name_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:name")
            amount_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")

            t.fill(name_loc, "orders_q1_v2")
            op1_ids = t.click(save_loc)["op_ids"]
            self.assertEqual(len(op1_ids), 1)
            op1 = op1_ids[0]

            # While op1 is in-flight, edit sibling column on same row and click Save
            t.clock.advance(50)
            t.fill(amount_loc, "9500")
            op2_ids = t.click(save_loc)["op_ids"]
            # Unchanged in-flight name draft must NOT be re-submitted
            self.assertEqual(len(op2_ids), 1)
            op2 = op2_ids[0]

            t.clock.advance(250)

            self.assertEqual(app.receipts_by_op[op1].status, "Committed")
            self.assertEqual(app.receipts_by_op[op1].data_version, 2)
            self.assertEqual(app.receipts_by_op[op2].status, "Committed")
            self.assertEqual(app.receipts_by_op[op2].data_version, 3)
            self.assertEqual(app.draft_edits, {})
            self.assertEqual(app.conflict_cells, {})
            self.assertEqual(app.conflict_banner_text, "")
            t.assert_node_value(name_loc, "orders_q1_v2")
            t.assert_node_value(amount_loc, "9500")

            db_path = t.workspace_dir / "dbx_test.sqlite3"
            conn = sqlite3.connect(str(db_path))
            try:
                name_val, amount_val, ver = conn.execute(
                    "SELECT name, amount, version FROM grid_rows WHERE id = 1"
                ).fetchone()
            finally:
                conn.close()
            self.assertEqual((name_val, amount_val, ver), ("orders_q1_v2", "9500", 3))

        res = run_ui_test(case, output_root=self.out_root)
        self.assertTrue(res.passed, res.error_message)
        self.assertTrue(res.teardown["quiescent"])

    def test_multi_column_save_with_inflight_column_reedit_and_queue_supersede_sqlite(self) -> None:
        @ui_test(name="dbx_multi_col_inflight_reedit_sqlite", kind="app")
        def case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            name_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:name")
            amount_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")

            # Save both columns: op1 (name) in-flight, op2 (amount) queued
            t.fill(name_loc, "orders_q1_v2")
            t.fill(amount_loc, "9500")
            op1, op2 = t.click(save_loc)["op_ids"]

            # While op1 is in-flight, edit name again and click Save -> op3 queued, amount not duplicated
            t.clock.advance(40)
            t.fill(name_loc, "orders_q1_v3")
            op3_ids = t.click(save_loc)["op_ids"]
            self.assertEqual(len(op3_ids), 1)
            op3 = op3_ids[0]

            # Edit name one more time before op1 finishes -> op4 supersedes queued op3
            t.clock.advance(20)
            t.fill(name_loc, "orders_q1_v4")
            op4_ids = t.click(save_loc)["op_ids"]
            self.assertEqual(len(op4_ids), 1)
            op4 = op4_ids[0]

            # Advance clock so op1 (v2), op2 (v3), op4 (v4) all complete sequentially
            t.clock.advance(400)

            self.assertEqual(app.receipts_by_op[op1].status, "LateDropped")
            self.assertEqual(app.receipts_by_op[op2].status, "Committed")
            self.assertEqual(app.receipts_by_op[op2].data_version, 3)
            self.assertEqual(app.receipts_by_op[op3].status, "LateDropped")
            self.assertEqual(app.receipts_by_op[op3].conflict_reason, f"SUPERSEDED_BY_OP_{op4}")
            self.assertEqual(app.receipts_by_op[op4].status, "Committed")
            self.assertEqual(app.receipts_by_op[op4].data_version, 4)
            self.assertEqual(app.draft_edits, {})
            self.assertEqual(app.conflict_cells, {})
            self.assertEqual(app.conflict_banner_text, "")
            t.assert_node_value(name_loc, "orders_q1_v4")
            t.assert_node_value(amount_loc, "9500")

            db_path = t.workspace_dir / "dbx_test.sqlite3"
            conn = sqlite3.connect(str(db_path))
            try:
                name_val, amount_val, ver = conn.execute(
                    "SELECT name, amount, version FROM grid_rows WHERE id = 1"
                ).fetchone()
            finally:
                conn.close()
            self.assertEqual((name_val, amount_val, ver), ("orders_q1_v4", "9500", 4))

        res = run_ui_test(case, output_root=self.out_root)
        self.assertTrue(res.passed, res.error_message)
        self.assertTrue(res.teardown["quiescent"])

    def test_cancel_queued_newer_op_restores_latest_op_so_inflight_commits_and_keeps_draft_sqlite(self) -> None:
        @ui_test(name="dbx_cancel_queued_newer_op_sqlite", kind="app")
        def case(t: UiTestContext) -> None:
            app = t.launch(launch_dbx_app, viewport=ViewportSpec(width=760, height=420))
            assert isinstance(app, DbxDataGridApp)

            name_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:name")
            amount_loc = SemanticLocator.by_virtual_ax("gridcell", "row:1:col:amount")
            save_loc = SemanticLocator.by_role("button", "Save")

            # Save both columns: op1 (name) in-flight, op2 (amount) queued
            t.fill(name_loc, "orders_q1_v2")
            t.fill(amount_loc, "9500")
            op1, op2 = t.click(save_loc)["op_ids"]

            # While op1 is in-flight, edit name to v3 and Save -> op3 queued
            t.clock.advance(50)
            t.fill(name_loc, "orders_q1_v3")
            op3_ids = t.click(save_loc)["op_ids"]
            self.assertEqual(len(op3_ids), 1)
            op3 = op3_ids[0]

            # Cancel queued op3 before op1 finishes
            self.assertTrue(app.cancel_pending_op(op3))
            self.assertEqual(app.receipts_by_op[op3].status, "Cancelled")
            self.assertEqual(app.latest_op_id_by_cell.get((1, "name")), op1)

            # Advance clock: op1 must Commit (NOT LateDropped), op2 must Commit at v3,
            # and newer uncommitted draft "orders_q1_v3" must remain preserved
            t.clock.advance(250)

            self.assertEqual(app.receipts_by_op[op1].status, "Committed")
            self.assertEqual(app.receipts_by_op[op1].data_version, 2)
            self.assertEqual(app.receipts_by_op[op2].status, "Committed")
            self.assertEqual(app.receipts_by_op[op2].data_version, 3)
            self.assertEqual(app.draft_edits, {(1, "name"): "orders_q1_v3"})
            self.assertEqual(app.conflict_cells, {})
            self.assertEqual(app.conflict_banner_text, "")
            t.assert_node_value(name_loc, "orders_q1_v3")
            t.assert_node_value(amount_loc, "9500")

            db_path = t.workspace_dir / "dbx_test.sqlite3"
            conn = sqlite3.connect(str(db_path))
            try:
                name_val, amount_val, ver = conn.execute(
                    "SELECT name, amount, version FROM grid_rows WHERE id = 1"
                ).fetchone()
            finally:
                conn.close()
            self.assertEqual((name_val, amount_val, ver), ("orders_q1_v2", "9500", 3))

        res = run_ui_test(case, output_root=self.out_root)
        self.assertTrue(res.passed, res.error_message)
        self.assertTrue(res.teardown["quiescent"])

if __name__ == "__main__":
    unittest.main(verbosity=2)

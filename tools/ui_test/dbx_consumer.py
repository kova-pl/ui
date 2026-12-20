"""Unified dataflow (`UI -> MutationIntent -> Core/Driver -> Result Store -> SnapshotSignal -> UI`),
public `TestDataProvider`, business-free Stage 1 fixture, and DBX DataGrid UI SDK test consumer
with both temporary SQLite and controllable conflict/timing drivers (`KOV-1733`).
"""

from __future__ import annotations

import copy
import dataclasses
import pathlib
import sqlite3
from typing import Any, Callable

from tools.ui_test.harness import (
    NativeIslandHole,
    SemanticNode,
    UiScopeManager,
    UiTestClock,
    ViewportSpec,
)


# ---------------------------------------------------------------------------
# Stage 1 Business-Free Fixture Component (for `t.mount(...)`)
# ---------------------------------------------------------------------------

class CounterListFixtureComponent:
    """Business-free component fixture for verifying `t.mount(...)`, semantic role/name,
    stable key disambiguation, VirtualAX nodes, native islands, and run isolation.
    """

    def __init__(
        self,
        *,
        props: dict[str, Any],
        data_provider: Any,
        viewport: ViewportSpec,
        clock: UiTestClock,
        scope: UiScopeManager,
    ) -> None:
        self.props = dict(props)
        self.data_provider = data_provider
        self.viewport = viewport
        self.clock = clock
        self.scope = scope
        self.count: int = int(props.get("initial_count", 0))
        self.items: list[dict[str, Any]] = list(props.get("items", []))
        self.status_text: str = str(props.get("initial_status", "idle"))
        self._revision: int = 1
        self._native_islands: list[NativeIslandHole] = list(props.get("native_islands", []))
        self._closed: bool = False

        if self.data_provider is not None and hasattr(self.data_provider, "subscribe"):
            unsub = self.data_provider.subscribe(self._on_provider_update)
            self.scope.register_subscription(unsub)
            self._on_provider_update()

    def _on_provider_update(self) -> None:
        if self._closed or self.data_provider is None:
            return
        self.items = list(self.data_provider.snapshot_rows())
        self._revision += 1

    def state_revision(self) -> int:
        return self._revision

    def native_islands(self) -> list[NativeIslandHole]:
        return list(self._native_islands)

    def semantic_nodes(self) -> list[SemanticNode]:
        nodes: list[SemanticNode] = [
            SemanticNode(
                node_id="counter.inc",
                role="button",
                name="Increment",
                stable_key="counter.increment",
                fixture_id="fix.increment",
                value=str(self.count),
                bounds=(24, 56, 140, 38),
                clickable=True,
                virtual_ax=False,
            ),
            SemanticNode(
                node_id="counter.value",
                role="status",
                name="Counter Value",
                stable_key="counter.value",
                fixture_id="fix.counter_value",
                value=str(self.count),
                bounds=(180, 56, 160, 38),
                clickable=False,
                virtual_ax=True,
            ),
            SemanticNode(
                node_id="counter.delayed",
                role="button",
                name="Schedule Delayed Bump",
                stable_key="counter.delayed",
                fixture_id="fix.delayed",
                value=self.status_text,
                bounds=(360, 56, 200, 38),
                clickable=True,
                virtual_ax=False,
            ),
        ]
        for idx, item in enumerate(self.items):
            row_id = str(item.get("id", idx))
            label = str(item.get("label", f"Item {row_id}"))
            y = 116 + idx * 44
            nodes.append(
                SemanticNode(
                    node_id=f"row.{row_id}.label",
                    role="gridcell",
                    name=f"Row {row_id}",
                    stable_key=f"item:{row_id}",
                    fixture_id=f"fix.item.{row_id}",
                    value=label,
                    bounds=(24, y, 260, 36),
                    clickable=True,
                    virtual_ax=True,
                )
            )
            # Intentionally duplicate role="button", name="Delete" to test ambiguity diagnostics!
            nodes.append(
                SemanticNode(
                    node_id=f"row.{row_id}.delete",
                    role="button",
                    name="Delete",
                    stable_key=f"item:{row_id}:delete",
                    fixture_id=f"fix.delete.{row_id}",
                    value="Delete",
                    bounds=(296, y, 96, 36),
                    clickable=True,
                    virtual_ax=True,
                )
            )
        return nodes

    def dispatch_click(self, node: SemanticNode) -> dict[str, Any]:
        if node.stable_key == "counter.increment":
            self.count += 1
            self.status_text = f"count={self.count}"
            self._revision += 1
            return {"handled": True, "count": self.count}
        if node.stable_key == "counter.delayed":
            self.status_text = "scheduled"
            cancelled = {"flag": False}
            task_handle = self.scope.register_task(lambda: cancelled.__setitem__("flag", True))

            def _fire() -> None:
                if cancelled["flag"] or self._closed:
                    return
                self.count += 10
                self.status_text = f"delayed_done={self.count}"
                self._revision += 1
                self.scope.complete_task(task_handle)

            self.clock.schedule(250, _fire)
            self._revision += 1
            return {"handled": True, "scheduled_delay_ms": 250}
        if node.stable_key.endswith(":delete"):
            item_id = node.stable_key.split(":")[1]
            self.items = [it for it in self.items if str(it.get("id")) != item_id]
            self.status_text = f"deleted:{item_id}"
            self._revision += 1
            return {"handled": True, "deleted_id": item_id}
        return {"handled": False}

    def dispatch_input(self, node: SemanticNode, text: str) -> dict[str, Any]:
        for it in self.items:
            if f"item:{it.get('id')}" == node.stable_key:
                it["label"] = text
                self._revision += 1
                return {"handled": True, "value": text}
        return {"handled": False}

    def render_summary_lines(self) -> list[str]:
        return [f"count={self.count}", f"items={len(self.items)}", f"status={self.status_text}"]

    def close(self) -> None:
        self._closed = True


# ---------------------------------------------------------------------------
# SnapshotSignal & TestDataProvider (mirroring x/ui/store/snapshot_signal.kova)
# ---------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class DeltaEnvelope:
    from_epoch: int
    to_epoch: int
    delta: dict[str, Any]


@dataclasses.dataclass(frozen=True)
class SnapshotPull:
    kind: str  # "Unchanged" | "Incremental" | "FullReset"
    epoch: int
    snapshot: Any
    deltas: tuple[DeltaEnvelope, ...] = ()
    reset_reason: str = ""


class SnapshotSignal:
    """Single-epoch versioned snapshot + bounded delta ring mirroring `x.ui.store.snapshot_signal`."""

    def __init__(self, initial_snapshot: Any, *, max_deltas: int = 32) -> None:
        self._epoch: int = 1
        self._snapshot: Any = copy.deepcopy(initial_snapshot)
        self._max_deltas: int = max(1, int(max_deltas))
        self._deltas: list[DeltaEnvelope] = []
        self._consumers: dict[int, int] = {}
        self._next_consumer_id: int = 1
        self._listeners: dict[int, Callable[[], None]] = {}

    @property
    def epoch(self) -> int:
        return self._epoch

    def register_consumer(self, listener: Callable[[], None] | None = None) -> int:
        cid = self._next_consumer_id
        self._next_consumer_id += 1
        self._consumers[cid] = 0  # Forces InitialBootstrap on first pull
        if listener is not None:
            self._listeners[cid] = listener
        return cid

    def unregister_consumer(self, cid: int) -> None:
        self._consumers.pop(cid, None)
        self._listeners.pop(cid, None)

    def publish(self, new_snapshot: Any, delta: dict[str, Any]) -> int:
        prev = self._epoch
        self._epoch += 1
        self._snapshot = copy.deepcopy(new_snapshot)
        self._deltas.append(DeltaEnvelope(from_epoch=prev, to_epoch=self._epoch, delta=dict(delta)))
        if len(self._deltas) > self._max_deltas:
            self._deltas = self._deltas[-self._max_deltas :]
        for cb in list(self._listeners.values()):
            cb()
        return self._epoch

    def pull(self, cid: int) -> SnapshotPull:
        if cid not in self._consumers:
            raise KeyError(f"Unknown SnapshotSignal consumer: {cid}")
        last_seen = self._consumers[cid]
        if last_seen == self._epoch:
            return SnapshotPull(kind="Unchanged", epoch=self._epoch, snapshot=copy.deepcopy(self._snapshot))
        if last_seen == 0:
            self._consumers[cid] = self._epoch
            return SnapshotPull(
                kind="FullReset",
                epoch=self._epoch,
                snapshot=copy.deepcopy(self._snapshot),
                reset_reason="InitialBootstrap",
            )
        if self._deltas and self._deltas[0].from_epoch <= last_seen:
            matching = tuple(d for d in self._deltas if d.from_epoch >= last_seen)
            self._consumers[cid] = self._epoch
            return SnapshotPull(
                kind="Incremental",
                epoch=self._epoch,
                snapshot=copy.deepcopy(self._snapshot),
                deltas=matching,
            )
        self._consumers[cid] = self._epoch
        return SnapshotPull(
            kind="FullReset",
            epoch=self._epoch,
            snapshot=copy.deepcopy(self._snapshot),
            reset_reason="CountRingOverflow",
        )


class TestDataProvider:
    """Public test `DataProvider` supporting batched arrival and incremental updates via `SnapshotSignal`."""

    def __init__(self, initial_rows: list[dict[str, Any]] | None = None) -> None:
        self._rows: list[dict[str, Any]] = [dict(r) for r in (initial_rows or [])]
        self.signal = SnapshotSignal(self._rows)

    def subscribe(self, listener: Callable[[], None]) -> Callable[[], None]:
        cid = self.signal.register_consumer(listener)
        return lambda: self.signal.unregister_consumer(cid)

    def push_batch(self, rows: list[dict[str, Any]]) -> int:
        self._rows.extend(dict(r) for r in rows)
        return self.signal.publish(self._rows, {"op": "batch_append", "count": len(rows)})

    def update_row(self, row_id: Any, patch: dict[str, Any]) -> int:
        for row in self._rows:
            if row.get("id") == row_id:
                row.update(patch)
                return self.signal.publish(self._rows, {"op": "row_update", "id": row_id, "patch": dict(patch)})
        raise KeyError(f"Row {row_id!r} not found in TestDataProvider")

    def snapshot_rows(self) -> list[dict[str, Any]]:
        return [dict(r) for r in self._rows]


# ---------------------------------------------------------------------------
# Stage 2 & 3 Unified Dataflow: DBX DataGrid Consumer (`DBX-7` / `DBX-13` contract)
# ---------------------------------------------------------------------------

@dataclasses.dataclass(frozen=True)
class MutationIntent:
    op_id: int
    row_id: int
    column: str
    expected_version: int
    new_value: str


@dataclasses.dataclass(frozen=True)
class MutationReceipt:
    op_id: int
    row_id: int
    column: str
    status: str  # "Committed" | "Conflict" | "Cancelled" | "LateDropped"
    data_version: int
    committed_value: str
    conflict_reason: str = ""
    ui_clock_ms: int = 0


class SqliteDbxDriver:
    """Real temporary SQLite driver in the isolated test workspace."""

    ALLOWED_COLUMNS: frozenset[str] = frozenset({"name", "amount"})
    _SELECT_SQL_BY_COLUMN: dict[str, str] = {
        "name": "SELECT name, version FROM grid_rows WHERE id = ?",
        "amount": "SELECT amount, version FROM grid_rows WHERE id = ?",
    }
    _UPDATE_SQL_BY_COLUMN: dict[str, str] = {
        "name": "UPDATE grid_rows SET name = ?, version = ? WHERE id = ?",
        "amount": "UPDATE grid_rows SET amount = ?, version = ? WHERE id = ?",
    }

    def __init__(self, db_path: pathlib.Path, initial_rows: list[dict[str, Any]]) -> None:
        self.db_path = db_path
        self.conn = sqlite3.connect(str(db_path))
        self.conn.execute(
            "CREATE TABLE IF NOT EXISTS grid_rows ("
            "id INTEGER PRIMARY KEY, name TEXT NOT NULL, amount TEXT NOT NULL, version INTEGER NOT NULL)"
        )
        for row in initial_rows:
            self.conn.execute(
                "INSERT OR REPLACE INTO grid_rows (id, name, amount, version) VALUES (?, ?, ?, ?)",
                (int(row["id"]), str(row["name"]), str(row["amount"]), int(row.get("version", 1))),
            )
        self.conn.commit()

    def load_rows(self) -> list[dict[str, Any]]:
        cur = self.conn.execute("SELECT id, name, amount, version FROM grid_rows ORDER BY id ASC")
        return [
            {"id": r[0], "name": r[1], "amount": r[2], "version": r[3]}
            for r in cur.fetchall()
        ]

    def submit_mutation(
        self,
        intent: MutationIntent,
        clock: UiTestClock,
        on_result: Callable[[MutationReceipt], None],
    ) -> Callable[[], None]:
        if intent.column not in self.ALLOWED_COLUMNS:
            raise ValueError(
                f"Disallowed column {intent.column!r}; allowed columns are {sorted(self.ALLOWED_COLUMNS)}"
            )
        select_sql = self._SELECT_SQL_BY_COLUMN[intent.column]
        update_sql = self._UPDATE_SQL_BY_COLUMN[intent.column]
        cancelled = {"flag": False}

        def _execute() -> None:
            if cancelled["flag"]:
                on_result(
                    MutationReceipt(
                        op_id=intent.op_id,
                        row_id=intent.row_id,
                        column=intent.column,
                        status="Cancelled",
                        data_version=intent.expected_version,
                        committed_value="",
                        conflict_reason="CANCELLED_BEFORE_COMMIT",
                        ui_clock_ms=clock.now_ms(),
                    )
                )
                return
            cur = self.conn.execute(select_sql, (intent.row_id,))
            row = cur.fetchone()
            if row is None:
                on_result(
                    MutationReceipt(
                        op_id=intent.op_id,
                        row_id=intent.row_id,
                        column=intent.column,
                        status="Conflict",
                        data_version=0,
                        committed_value="",
                        conflict_reason="ROW_NOT_FOUND",
                        ui_clock_ms=clock.now_ms(),
                    )
                )
                return
            current_val, current_ver = str(row[0]), int(row[1])
            if current_ver != intent.expected_version:
                on_result(
                    MutationReceipt(
                        op_id=intent.op_id,
                        row_id=intent.row_id,
                        column=intent.column,
                        status="Conflict",
                        data_version=current_ver,
                        committed_value=current_val,
                        conflict_reason=f"OPTIMISTIC_LOCK_MISMATCH(expected={intent.expected_version},actual={current_ver})",
                        ui_clock_ms=clock.now_ms(),
                    )
                )
                return
            next_ver = current_ver + 1
            self.conn.execute(
                update_sql,
                (intent.new_value, next_ver, intent.row_id),
            )
            self.conn.commit()
            on_result(
                MutationReceipt(
                    op_id=intent.op_id,
                    row_id=intent.row_id,
                    column=intent.column,
                    status="Committed",
                    data_version=next_ver,
                    committed_value=intent.new_value,
                    ui_clock_ms=clock.now_ms(),
                )
            )

        timer_id = clock.schedule(100, _execute)

        def _cancel() -> None:
            cancelled["flag"] = True
            clock.cancel(timer_id)

        return _cancel

    def close(self) -> None:
        self.conn.close()


class ControllableDbxDriver:
    """Controllable async driver for deterministic timing, conflict injection, cancellation, and late arrivals."""

    def __init__(
        self,
        initial_rows: list[dict[str, Any]],
        *,
        default_delay_ms: int = 120,
        inject_conflict_for_row: dict[int, tuple[str, int, str]] | None = None,
    ) -> None:
        self._rows: dict[int, dict[str, Any]] = {int(r["id"]): dict(r) for r in initial_rows}
        self.default_delay_ms = int(default_delay_ms)
        # row_id -> (server_value, server_version, conflict_reason)
        self.inject_conflict_for_row: dict[int, tuple[str, int, str]] = dict(inject_conflict_for_row or {})
        self.submitted_intents: list[MutationIntent] = []
        self._pending_deliveries: dict[int, Callable[[], None]] = {}
        self.manual_delivery: bool = False

    def load_rows(self) -> list[dict[str, Any]]:
        return [dict(self._rows[k]) for k in sorted(self._rows.keys())]

    def submit_mutation(
        self,
        intent: MutationIntent,
        clock: UiTestClock,
        on_result: Callable[[MutationReceipt], None],
    ) -> Callable[[], None]:
        self.submitted_intents.append(intent)
        cancelled = {"flag": False}

        def _deliver() -> None:
            self._pending_deliveries.pop(intent.op_id, None)
            if cancelled["flag"]:
                on_result(
                    MutationReceipt(
                        op_id=intent.op_id,
                        row_id=intent.row_id,
                        column=intent.column,
                        status="Cancelled",
                        data_version=intent.expected_version,
                        committed_value=str(self._rows[intent.row_id][intent.column]),
                        conflict_reason="OPERATION_CANCELLED",
                        ui_clock_ms=clock.now_ms(),
                    )
                )
                return

            if intent.row_id in self.inject_conflict_for_row:
                srv_val, srv_ver, reason = self.inject_conflict_for_row[intent.row_id]
                self._rows[intent.row_id][intent.column] = srv_val
                self._rows[intent.row_id]["version"] = srv_ver
                on_result(
                    MutationReceipt(
                        op_id=intent.op_id,
                        row_id=intent.row_id,
                        column=intent.column,
                        status="Conflict",
                        data_version=srv_ver,
                        committed_value=srv_val,
                        conflict_reason=reason,
                        ui_clock_ms=clock.now_ms(),
                    )
                )
                return

            row = self._rows[intent.row_id]
            if int(row["version"]) != intent.expected_version:
                on_result(
                    MutationReceipt(
                        op_id=intent.op_id,
                        row_id=intent.row_id,
                        column=intent.column,
                        status="Conflict",
                        data_version=int(row["version"]),
                        committed_value=str(row[intent.column]),
                        conflict_reason="OPTIMISTIC_LOCK_VERSION_MISMATCH",
                        ui_clock_ms=clock.now_ms(),
                    )
                )
                return

            next_ver = int(row["version"]) + 1
            row[intent.column] = intent.new_value
            row["version"] = next_ver
            on_result(
                MutationReceipt(
                    op_id=intent.op_id,
                    row_id=intent.row_id,
                    column=intent.column,
                    status="Committed",
                    data_version=next_ver,
                    committed_value=intent.new_value,
                    ui_clock_ms=clock.now_ms(),
                )
            )

        if self.manual_delivery:
            self._pending_deliveries[intent.op_id] = _deliver
            return lambda: cancelled.__setitem__("flag", True)

        timer_id = clock.schedule(self.default_delay_ms, _deliver)

        def _cancel() -> None:
            cancelled["flag"] = True
            clock.cancel(timer_id)

        return _cancel

    def deliver_pending(self, op_id: int) -> bool:
        fn = self._pending_deliveries.get(op_id)
        if fn is None:
            return False
        fn()
        return True

    def close(self) -> None:
        self._pending_deliveries.clear()


class DbxResultStore:
    """Core Result Store publishing versioned snapshots through `SnapshotSignal`."""

    def __init__(self, initial_rows: list[dict[str, Any]]) -> None:
        self._rows: dict[int, dict[str, Any]] = {int(r["id"]): dict(r) for r in initial_rows}
        self.data_version: int = max((int(r.get("version", 1)) for r in initial_rows), default=1)
        self.signal = SnapshotSignal(self._snapshot_payload())

    def _snapshot_payload(self) -> dict[str, Any]:
        return {
            "data_version": self.data_version,
            "rows": [dict(self._rows[k]) for k in sorted(self._rows.keys())],
        }

    def apply_committed_receipt(self, receipt: MutationReceipt) -> int:
        row = self._rows[receipt.row_id]
        row[receipt.column] = receipt.committed_value
        row["version"] = receipt.data_version
        self.data_version = max(self.data_version, receipt.data_version)
        return self.signal.publish(
            self._snapshot_payload(),
            {
                "op": "cell_commit",
                "op_id": receipt.op_id,
                "row_id": receipt.row_id,
                "column": receipt.column,
                "value": receipt.committed_value,
                "version": receipt.data_version,
            },
        )

    def apply_server_conflict_snapshot(self, receipt: MutationReceipt) -> int:
        row = self._rows[receipt.row_id]
        row[receipt.column] = receipt.committed_value
        row["version"] = receipt.data_version
        self.data_version = max(self.data_version, receipt.data_version)
        return self.signal.publish(
            self._snapshot_payload(),
            {
                "op": "conflict_sync",
                "op_id": receipt.op_id,
                "row_id": receipt.row_id,
                "column": receipt.column,
                "server_value": receipt.committed_value,
                "version": receipt.data_version,
            },
        )


class DbxDataGridApp:
    """UI SDK test consumer simulating DBX DataGrid (`DBX-7` / `DBX-13`).

    Dataflow:
      UI edit -> local draft state (dirty cell text changes immediately)
      UI Save click -> MutationIntent(op_id) -> Core/Driver -> Result Store -> SnapshotSignal -> UI
    """

    def __init__(
        self,
        *,
        workspace_dir: pathlib.Path,
        driver: SqliteDbxDriver | ControllableDbxDriver,
        clock: UiTestClock,
        scope: UiScopeManager,
        viewport: ViewportSpec,
    ) -> None:
        self.workspace_dir = workspace_dir
        self.driver = driver
        self.clock = clock
        self.scope = scope
        self.viewport = viewport

        initial_rows = driver.load_rows()
        self.store = DbxResultStore(initial_rows)
        self._consumer_id = self.store.signal.register_consumer(self._on_store_signal)
        self.scope.register_subscription(lambda: self.store.signal.unregister_consumer(self._consumer_id))

        # UI state (consumed strictly from SnapshotSignal + local draft buffer)
        self.ui_consumed_epoch: int = 0
        self.ui_consumed_version: int = 0
        self.ui_rows: list[dict[str, Any]] = []
        self.draft_edits: dict[tuple[int, str], str] = {}
        self.conflict_cells: dict[tuple[int, str], MutationReceipt] = {}
        self.focused_cell: tuple[int, str] | None = None
        self.save_status_text: str = "Ready"
        self.conflict_banner_text: str = ""
        self._next_op_id: int = 1
        self.inflight_ops: dict[int, tuple[MutationIntent, Callable[[], None], int]] = {}
        self._inflight_attempt_state: dict[int, dict[str, bool]] = {}
        self._queued_row_ops: dict[int, list[tuple[int, str, str]]] = {}
        self.receipts_by_op: dict[int, MutationReceipt] = {}
        self.latest_op_id_by_cell: dict[tuple[int, str], int] = {}
        self._revision: int = 0
        self._closed: bool = False

        self._on_store_signal()

    def _on_store_signal(self) -> None:
        if self._closed:
            return
        pull = self.store.signal.pull(self._consumer_id)
        if pull.kind != "Unchanged":
            self.ui_consumed_epoch = pull.epoch
            self.ui_consumed_version = int(pull.snapshot["data_version"])
            self.ui_rows = list(pull.snapshot["rows"])
            self._revision += 1

    def state_revision(self) -> int:
        return self._revision

    def native_islands(self) -> list[NativeIslandHole]:
        return []

    def semantic_nodes(self) -> list[SemanticNode]:
        nodes: list[SemanticNode] = [
            SemanticNode(
                node_id="toolbar.save",
                role="button",
                name="Save",
                stable_key="dbx.toolbar.save",
                fixture_id="fix.save",
                value="Save",
                bounds=(24, 52, 110, 36),
                clickable=True,
                disabled=(len(self.draft_edits) == 0),
                virtual_ax=False,
            ),
            SemanticNode(
                node_id="toolbar.cancel",
                role="button",
                name="Cancel Pending Save",
                stable_key="dbx.toolbar.cancel",
                fixture_id="fix.cancel",
                value="Cancel",
                bounds=(146, 52, 160, 36),
                clickable=True,
                disabled=(len(self.inflight_ops) == 0 and not self._has_queued_ops()),
                virtual_ax=False,
            ),
            SemanticNode(
                node_id="toolbar.status",
                role="status",
                name="Save Status",
                stable_key="dbx.toolbar.status",
                fixture_id="fix.status",
                value=self.save_status_text,
                bounds=(320, 52, 340, 36),
                clickable=False,
                virtual_ax=False,
            ),
            SemanticNode(
                node_id="toolbar.conflict",
                role="alert",
                name="Conflict Banner",
                stable_key="dbx.toolbar.conflict",
                fixture_id="fix.conflict",
                value=self.conflict_banner_text,
                bounds=(24, 98, 636, 34),
                clickable=False,
                virtual_ax=False,
            ),
        ]

        columns = [("name", 220), ("amount", 180)]
        for r_idx, row in enumerate(self.ui_rows):
            row_id = int(row["id"])
            y = 148 + r_idx * 44
            x = 24
            for col_name, col_w in columns:
                cell_key = (row_id, col_name)
                is_dirty = cell_key in self.draft_edits
                has_conflict = cell_key in self.conflict_cells
                display_val = self.draft_edits[cell_key] if is_dirty else str(row[col_name])
                nodes.append(
                    SemanticNode(
                        node_id=f"cell.{row_id}.{col_name}",
                        role="gridcell",
                        name=f"Row {row_id} {col_name}",
                        stable_key=f"row:{row_id}:col:{col_name}",
                        fixture_id=f"fix.cell.{row_id}.{col_name}",
                        value=display_val,
                        bounds=(x, y, col_w, 36),
                        clickable=True,
                        focused=(self.focused_cell == cell_key),
                        selected=(self.focused_cell == cell_key),
                        virtual_ax=True,
                        metadata={
                            "row_id": row_id,
                            "column": col_name,
                            "committed_value": str(row[col_name]),
                            "data_version": int(row["version"]),
                            "dirty": is_dirty,
                            "conflict": has_conflict,
                        },
                    )
                )
                x += col_w + 12
        return nodes

    @staticmethod
    def _format_conflict_banner(receipt: MutationReceipt) -> str:
        return (
            f"Conflict op#{receipt.op_id}: {receipt.conflict_reason} "
            f"(server={receipt.committed_value!r} v{receipt.data_version})"
        )

    def _has_queued_ops(self) -> bool:
        return any(bool(q) for q in self._queued_row_ops.values())

    def _has_other_column_inflight(self, row_id: int, column: str) -> bool:
        return any(
            intent.row_id == row_id and intent.column != column
            for intent, _, _ in self.inflight_ops.values()
        )

    def _has_any_inflight_for_row(self, row_id: int) -> bool:
        return any(intent.row_id == row_id for intent, _, _ in self.inflight_ops.values())

    def _pending_target_value_for_cell(self, row_id: int, col_name: str) -> str | None:
        queue = self._queued_row_ops.get(row_id)
        if queue:
            for _queued_op_id, queued_col, queued_val in reversed(queue):
                if queued_col == col_name:
                    return queued_val
        latest_inflight: tuple[int, str] | None = None
        for oid, (intent, _, _) in self.inflight_ops.items():
            if intent.row_id == row_id and intent.column == col_name:
                if latest_inflight is None or oid > latest_inflight[0]:
                    latest_inflight = (oid, intent.new_value)
        return latest_inflight[1] if latest_inflight is not None else None

    def _refresh_latest_op_id_for_cell(self, row_id: int, col_name: str) -> None:
        cell_key = (row_id, col_name)
        candidates: list[int] = [
            oid
            for oid, (intent, _, _) in self.inflight_ops.items()
            if intent.row_id == row_id and intent.column == col_name
        ]
        for queued_op_id, queued_col, _ in self._queued_row_ops.get(row_id, []):
            if queued_col == col_name:
                candidates.append(queued_op_id)
        for oid, receipt in self.receipts_by_op.items():
            if receipt.row_id == row_id and receipt.column == col_name and receipt.status != "Cancelled":
                candidates.append(oid)
        if candidates:
            self.latest_op_id_by_cell[cell_key] = max(candidates)
        else:
            self.latest_op_id_by_cell.pop(cell_key, None)

    def _rebase_stale_inflight_for_row(self, row_id: int, new_version: int) -> None:
        if self._closed:
            return
        to_rebase: list[tuple[int, MutationIntent, Callable[[], None], int]] = []
        for oid, (intent, cancel_fn, task_handle) in list(self.inflight_ops.items()):
            if intent.row_id != row_id or intent.expected_version >= new_version:
                continue
            if self.latest_op_id_by_cell.get((intent.row_id, intent.column)) != oid:
                continue
            to_rebase.append((oid, intent, cancel_fn, task_handle))

        for oid, intent, cancel_fn, task_handle in to_rebase:
            if oid not in self.inflight_ops:
                continue
            self.inflight_ops.pop(oid, None)
            old_attempt = self._inflight_attempt_state.pop(oid, None)
            if old_attempt is not None:
                old_attempt["abandoned"] = True
            cancel_fn()
            self.scope.complete_task(task_handle)
            self._dispatch_op(oid, intent.row_id, intent.column, intent.new_value)

    def _dispatch_next_queued_for_row(self, row_id: int) -> None:
        if self._closed or self._has_any_inflight_for_row(row_id):
            return
        queue = self._queued_row_ops.get(row_id)
        if not queue:
            return
        while queue:
            next_op_id, next_col, next_val = queue.pop(0)
            if not queue:
                self._queued_row_ops.pop(row_id, None)
            latest_for_cell = self.latest_op_id_by_cell.get((row_id, next_col))
            if latest_for_cell is not None and next_op_id < latest_for_cell:
                row = next((r for r in self.ui_rows if int(r["id"]) == row_id), None)
                cur_ver = int(row["version"]) if row is not None else 0
                self.receipts_by_op[next_op_id] = MutationReceipt(
                    op_id=next_op_id,
                    row_id=row_id,
                    column=next_col,
                    status="LateDropped",
                    data_version=cur_ver,
                    committed_value=str(row[next_col]) if row is not None else "",
                    conflict_reason=f"SUPERSEDED_BY_OP_{latest_for_cell}",
                    ui_clock_ms=self.clock.now_ms(),
                )
                self.save_status_text = f"Late op#{next_op_id} dropped"
                self._revision += 1
                continue
            self._dispatch_op(next_op_id, row_id, next_col, next_val)
            return

    def _cancel_queued_for_row(self, row_id: int, *, reason: str) -> list[int]:
        queued = self._queued_row_ops.pop(row_id, [])
        if not queued:
            return []
        row = next((r for r in self.ui_rows if int(r["id"]) == row_id), None)
        cur_ver = int(row["version"]) if row is not None else 0
        cancelled_ids: list[int] = []
        affected_cols: set[str] = set()
        for op_id, col_name, _new_val in queued:
            self.receipts_by_op[op_id] = MutationReceipt(
                op_id=op_id,
                row_id=row_id,
                column=col_name,
                status="Cancelled",
                data_version=cur_ver,
                committed_value="",
                conflict_reason=reason,
                ui_clock_ms=self.clock.now_ms(),
            )
            cancelled_ids.append(op_id)
            affected_cols.add(col_name)
        for col_name in affected_cols:
            self._refresh_latest_op_id_for_cell(row_id, col_name)
        self._revision += 1
        return cancelled_ids

    def _dispatch_op(self, op_id: int, row_id: int, col_name: str, new_val: str) -> None:
        row = next(r for r in self.ui_rows if int(r["id"]) == row_id)
        intent = MutationIntent(
            op_id=op_id,
            row_id=row_id,
            column=col_name,
            expected_version=int(row["version"]),
            new_value=new_val,
        )
        self.save_status_text = f"Saving op#{op_id}..."

        task_holder: dict[str, int] = {}
        attempt_state: dict[str, bool] = {"abandoned": False}

        def _make_handler(
            bound_intent: MutationIntent,
            holder: dict[str, int],
            attempt: dict[str, bool],
        ) -> Callable[[MutationReceipt], None]:
            def _on_receipt(raw_receipt: MutationReceipt) -> None:
                if attempt["abandoned"]:
                    return
                if self._inflight_attempt_state.get(bound_intent.op_id) is attempt:
                    self._inflight_attempt_state.pop(bound_intent.op_id, None)
                    self.inflight_ops.pop(bound_intent.op_id, None)
                if "task" in holder:
                    self.scope.complete_task(holder["task"])
                cell_key = (bound_intent.row_id, bound_intent.column)
                latest_for_cell = self.latest_op_id_by_cell.get(cell_key)
                # Late response arriving after a newer op superseded this cell
                if latest_for_cell is not None and bound_intent.op_id < latest_for_cell and raw_receipt.status != "Cancelled":
                    late = dataclasses.replace(
                        raw_receipt,
                        status="LateDropped",
                        conflict_reason=f"SUPERSEDED_BY_OP_{latest_for_cell}",
                    )
                    self.receipts_by_op[bound_intent.op_id] = late
                    self.save_status_text = f"Late op#{bound_intent.op_id} dropped"
                    if raw_receipt.status == "Committed":
                        cur_row = next((r for r in self.ui_rows if int(r["id"]) == bound_intent.row_id), None)
                        cur_row_ver = int(cur_row["version"]) if cur_row is not None else 0
                        if raw_receipt.data_version > cur_row_ver:
                            self.store.apply_committed_receipt(raw_receipt)
                            self._rebase_stale_inflight_for_row(bound_intent.row_id, raw_receipt.data_version)
                    self._revision += 1
                    self._dispatch_next_queued_for_row(bound_intent.row_id)
                    return

                self.receipts_by_op[bound_intent.op_id] = raw_receipt
                if raw_receipt.status == "Committed":
                    if self.draft_edits.get(cell_key) == bound_intent.new_value:
                        self.draft_edits.pop(cell_key, None)
                    removed_conflict = self.conflict_cells.pop(cell_key, None)
                    if not self.conflict_cells:
                        self.conflict_banner_text = ""
                    elif removed_conflict is not None:
                        remaining = next(reversed(self.conflict_cells.values()))
                        self.conflict_banner_text = self._format_conflict_banner(remaining)
                    self.save_status_text = f"Saved op#{raw_receipt.op_id} v{raw_receipt.data_version}"
                    self.store.apply_committed_receipt(raw_receipt)
                    self._rebase_stale_inflight_for_row(bound_intent.row_id, raw_receipt.data_version)
                    self._dispatch_next_queued_for_row(bound_intent.row_id)
                elif raw_receipt.status == "Conflict":
                    # IMPORTANT: Draft text remains visible in the cell, while conflict state
                    # and business receipt are preserved so draft text NEVER masks commit failure!
                    self.conflict_cells[cell_key] = raw_receipt
                    self.save_status_text = f"Conflict on op#{raw_receipt.op_id}"
                    self.conflict_banner_text = self._format_conflict_banner(raw_receipt)
                    self.store.apply_server_conflict_snapshot(raw_receipt)
                    self._cancel_queued_for_row(
                        bound_intent.row_id,
                        reason="PRECEDING_ROW_MUTATION_CONFLICT",
                    )
                elif raw_receipt.status == "Cancelled":
                    self._refresh_latest_op_id_for_cell(bound_intent.row_id, bound_intent.column)
                    self.save_status_text = f"Cancelled op#{raw_receipt.op_id}"
                    self._revision += 1
                    self._dispatch_next_queued_for_row(bound_intent.row_id)
                else:
                    self.save_status_text = f"Status {raw_receipt.status} op#{raw_receipt.op_id}"
                    self._revision += 1
                    self._dispatch_next_queued_for_row(bound_intent.row_id)

            return _on_receipt

        cancel_driver_fn = self.driver.submit_mutation(
            intent,
            self.clock,
            _make_handler(intent, task_holder, attempt_state),
        )
        task_handle = self.scope.register_task(cancel_driver_fn)
        task_holder["task"] = task_handle
        self._inflight_attempt_state[op_id] = attempt_state
        self.inflight_ops[op_id] = (intent, cancel_driver_fn, task_handle)

    def _submit_drafts(self) -> list[int]:
        op_ids: list[int] = []
        for (row_id, col_name), new_val in list(self.draft_edits.items()):
            if self._pending_target_value_for_cell(row_id, col_name) == new_val:
                continue
            op_id = self._next_op_id
            self._next_op_id += 1
            self.latest_op_id_by_cell[(row_id, col_name)] = op_id
            op_ids.append(op_id)
            if self._has_other_column_inflight(row_id, col_name) or self._queued_row_ops.get(row_id):
                self._queued_row_ops.setdefault(row_id, []).append((op_id, col_name, new_val))
            else:
                self._dispatch_op(op_id, row_id, col_name, new_val)
        self._revision += 1
        return op_ids

    def cancel_pending_op(self, op_id: int) -> bool:
        entry = self.inflight_ops.pop(op_id, None)
        if entry is not None:
            intent, cancel_fn, task_handle = entry
            old_attempt = self._inflight_attempt_state.pop(op_id, None)
            if old_attempt is not None:
                old_attempt["abandoned"] = True
            cancel_fn()
            self.scope.complete_task(task_handle)
            receipt = MutationReceipt(
                op_id=op_id,
                row_id=intent.row_id,
                column=intent.column,
                status="Cancelled",
                data_version=intent.expected_version,
                committed_value="",
                conflict_reason="USER_CANCELLED",
                ui_clock_ms=self.clock.now_ms(),
            )
            self.receipts_by_op[op_id] = receipt
            self._refresh_latest_op_id_for_cell(intent.row_id, intent.column)
            cur_row = next((r for r in self.ui_rows if int(r["id"]) == intent.row_id), None)
            if cur_row is not None:
                self._rebase_stale_inflight_for_row(intent.row_id, int(cur_row["version"]))
            self.save_status_text = f"Cancelled op#{op_id}"
            self._revision += 1
            self._dispatch_next_queued_for_row(intent.row_id)
            return True

        for row_id, queue in list(self._queued_row_ops.items()):
            for idx, (queued_op_id, col_name, _new_val) in enumerate(queue):
                if queued_op_id == op_id:
                    queue.pop(idx)
                    if not queue:
                        self._queued_row_ops.pop(row_id, None)
                    row = next((r for r in self.ui_rows if int(r["id"]) == row_id), None)
                    cur_ver = int(row["version"]) if row is not None else 0
                    self.receipts_by_op[op_id] = MutationReceipt(
                        op_id=op_id,
                        row_id=row_id,
                        column=col_name,
                        status="Cancelled",
                        data_version=cur_ver,
                        committed_value="",
                        conflict_reason="USER_CANCELLED",
                        ui_clock_ms=self.clock.now_ms(),
                    )
                    self._refresh_latest_op_id_for_cell(row_id, col_name)
                    if row is not None:
                        self._rebase_stale_inflight_for_row(row_id, cur_ver)
                    self.save_status_text = f"Cancelled op#{op_id}"
                    self._revision += 1
                    self._dispatch_next_queued_for_row(row_id)
                    return True
        return False

    def dispatch_click(self, node: SemanticNode) -> dict[str, Any]:
        if node.stable_key == "dbx.toolbar.save":
            op_ids = self._submit_drafts()
            return {"handled": True, "op_ids": op_ids}
        if node.stable_key == "dbx.toolbar.cancel":
            cancelled_ids: list[int] = []
            for row_id in list(self._queued_row_ops.keys()):
                cancelled_ids.extend(self._cancel_queued_for_row(row_id, reason="USER_CANCELLED"))
            for oid in list(self.inflight_ops.keys()):
                if self.cancel_pending_op(oid):
                    cancelled_ids.append(oid)
            return {"handled": True, "cancelled_op_ids": cancelled_ids}
        if node.role == "gridcell":
            self.focused_cell = (int(node.metadata["row_id"]), str(node.metadata["column"]))
            self._revision += 1
            return {"handled": True, "focused": self.focused_cell}
        return {"handled": False}

    def dispatch_input(self, node: SemanticNode, text: str) -> dict[str, Any]:
        if node.role == "gridcell":
            cell_key = (int(node.metadata["row_id"]), str(node.metadata["column"]))
            self.focused_cell = cell_key
            self.draft_edits[cell_key] = text
            self.save_status_text = f"Draft edited ({cell_key[0]}.{cell_key[1]})"
            self._revision += 1
            return {"handled": True, "cell": cell_key, "draft_value": text}
        return {"handled": False}

    def render_summary_lines(self) -> list[str]:
        return [
            f"version={self.ui_consumed_version}",
            f"epoch={self.ui_consumed_epoch}",
            f"status={self.save_status_text}",
            f"conflict={self.conflict_banner_text}",
        ]

    def close(self) -> None:
        self._closed = True
        self._queued_row_ops.clear()
        for op_id in list(self.inflight_ops.keys()):
            _, cancel_fn, _ = self.inflight_ops.pop(op_id)
            old_attempt = self._inflight_attempt_state.pop(op_id, None)
            if old_attempt is not None:
                old_attempt["abandoned"] = True
            cancel_fn()
        self._inflight_attempt_state.clear()
        self.driver.close()


def launch_dbx_app(
    *,
    workspace_dir: pathlib.Path,
    driver: SqliteDbxDriver | ControllableDbxDriver | None = None,
    clock: UiTestClock,
    scope: UiScopeManager,
    viewport: ViewportSpec,
    initial_rows: list[dict[str, Any]] | None = None,
) -> DbxDataGridApp:
    """Application launch entry reused by `t.launch(launch_dbx_app, ...)`."""
    rows = initial_rows or [
        {"id": 1, "name": "orders_q1", "amount": "1200", "version": 1},
        {"id": 2, "name": "orders_q2", "amount": "2400", "version": 1},
    ]
    eff_driver = driver if driver is not None else SqliteDbxDriver(workspace_dir / "dbx_test.sqlite3", rows)
    return DbxDataGridApp(
        workspace_dir=workspace_dir,
        driver=eff_driver,
        clock=clock,
        scope=scope,
        viewport=viewport,
    )

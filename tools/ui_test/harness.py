"""Core `@ui_test` harness: deterministic UiClock, isolated scopes, VirtualAX locators,
capture provenance honesty, software-reference PNG rendering, and `t.mount(...)`/`t.launch(...)`.
"""

from __future__ import annotations

import dataclasses
import hashlib
import pathlib
import secrets
import shutil
import struct
import tempfile
import time
import zlib
from typing import Any, Callable, Protocol

from tools.ui_dev_session.evidence_bundle import (
    ActionRecord,
    EnvironmentFingerprint,
    EvidenceIdentity,
    StageLatencyRecord,
)


class CaptureKind:
    SIM_SEMANTIC_ONLY = "SimSemanticOnly"
    SOFTWARE_REFERENCE = "SoftwareReference"
    GPU_OFFSCREEN = "GpuOffscreen"
    REAL_NATIVE_WINDOW = "RealNativeWindow"


class CaptureHonestyError(RuntimeError):
    def __init__(self, code: str, message: str, details: dict[str, Any] | None = None) -> None:
        super().__init__(f"[{code}] {message}")
        self.code = code
        self.message = message
        self.details = details or {}


class LocatorError(LookupError):
    def __init__(self, code: str, message: str, details: dict[str, Any] | None = None) -> None:
        super().__init__(f"[{code}] {message}")
        self.code = code
        self.message = message
        self.details = details or {}


@dataclasses.dataclass(frozen=True)
class ViewportSpec:
    width: int = 960
    height: int = 540
    scale_factor: float = 1.0


@dataclasses.dataclass(frozen=True)
class NativeIslandHole:
    node_id: str
    native_class: str
    bounds: tuple[int, int, int, int]  # (x, y, w, h)
    composited_by_host: bool = False


@dataclasses.dataclass(frozen=True)
class SemanticNode:
    node_id: str
    role: str
    name: str
    stable_key: str = ""
    fixture_id: str = ""
    value: str = ""
    bounds: tuple[int, int, int, int] = (0, 0, 100, 32)
    clickable: bool = True
    focused: bool = False
    selected: bool = False
    disabled: bool = False
    virtual_ax: bool = False
    metadata: dict[str, Any] = dataclasses.field(default_factory=dict)

    def to_ax_dict(self) -> dict[str, Any]:
        return {
            "node_id": self.node_id,
            "role": self.role,
            "name": self.name,
            "stable_key": self.stable_key,
            "fixture_id": self.fixture_id,
            "value": self.value,
            "bounds": list(self.bounds),
            "clickable": self.clickable,
            "focused": self.focused,
            "selected": self.selected,
            "disabled": self.disabled,
            "virtual_ax": self.virtual_ax,
            "metadata": dict(self.metadata),
        }


@dataclasses.dataclass(frozen=True)
class SemanticLocator:
    role: str | None = None
    name: str | None = None
    stable_key: str | None = None
    fixture_id: str | None = None
    virtual_ax_only: bool = False

    @staticmethod
    def by_role(role: str, name: str | None = None) -> "SemanticLocator":
        return SemanticLocator(role=role, name=name)

    @staticmethod
    def by_key(stable_key: str, *, role: str | None = None) -> "SemanticLocator":
        return SemanticLocator(role=role, stable_key=stable_key)

    @staticmethod
    def by_fixture_id(fixture_id: str) -> "SemanticLocator":
        return SemanticLocator(fixture_id=fixture_id)

    @staticmethod
    def by_virtual_ax(role: str, stable_key: str) -> "SemanticLocator":
        return SemanticLocator(role=role, stable_key=stable_key, virtual_ax_only=True)

    def describe(self) -> str:
        parts: list[str] = []
        if self.role is not None:
            parts.append(f"role={self.role!r}")
        if self.name is not None:
            parts.append(f"name={self.name!r}")
        if self.stable_key is not None:
            parts.append(f"stable_key={self.stable_key!r}")
        if self.fixture_id is not None:
            parts.append(f"fixture_id={self.fixture_id!r}")
        if self.virtual_ax_only:
            parts.append("virtual_ax=True")
        return f"Locator({', '.join(parts)})"


def resolve_locator(nodes: list[SemanticNode], locator: SemanticLocator, *, frame_id: int = 0) -> SemanticNode:
    """Resolves a semantic locator with diagnostic errors on missing or ambiguous matches."""
    matches: list[SemanticNode] = []
    for node in nodes:
        if locator.virtual_ax_only and not node.virtual_ax:
            continue
        if locator.role is not None and node.role != locator.role:
            continue
        if locator.name is not None and node.name != locator.name:
            continue
        if locator.stable_key is not None and node.stable_key != locator.stable_key:
            continue
        if locator.fixture_id is not None and node.fixture_id != locator.fixture_id:
            continue
        matches.append(node)

    if len(matches) == 0:
        available = [
            {
                "role": n.role,
                "name": n.name,
                "stable_key": n.stable_key,
                "fixture_id": n.fixture_id,
                "virtual_ax": n.virtual_ax,
            }
            for n in nodes[:16]
        ]
        raise LocatorError(
            "LOCATOR_MISSING",
            f"No semantic node matched {locator.describe()} at frame {frame_id}. "
            f"Available nodes ({len(nodes)} total): {available}",
            details={
                "locator": locator.describe(),
                "frame_id": frame_id,
                "total_nodes": len(nodes),
                "available_nodes": available,
            },
        )

    if len(matches) > 1:
        candidates = [
            {
                "node_id": n.node_id,
                "role": n.role,
                "name": n.name,
                "stable_key": n.stable_key,
                "fixture_id": n.fixture_id,
                "virtual_ax": n.virtual_ax,
                "bounds": list(n.bounds),
            }
            for n in matches
        ]
        raise LocatorError(
            "LOCATOR_AMBIGUOUS",
            f"Locator {locator.describe()} matched {len(matches)} nodes at frame {frame_id}; "
            f"narrow by stable_key or fixture_id. Candidates: {candidates}",
            details={
                "locator": locator.describe(),
                "frame_id": frame_id,
                "match_count": len(matches),
                "candidates": candidates,
            },
        )

    return matches[0]


@dataclasses.dataclass
class _ScheduledTimer:
    handle_id: int
    deadline_ms: int
    callback: Callable[[], None]
    cancelled: bool = False


class UiTestClock:
    """Deterministic controllable `UiClock` mirroring `x/ui/clock.kova::SeekableClock`."""

    MAX_CALLBACKS_PER_DRIVE = 512

    def __init__(self, start_ms: int = 0) -> None:
        self._now_ms: int = int(start_ms)
        self._next_id: int = 1
        self._timers: list[_ScheduledTimer] = []
        self._driving: bool = False

    def now_ms(self) -> int:
        return self._now_ms

    def schedule(self, delay_ms: int, callback: Callable[[], None]) -> int:
        if delay_ms < 0:
            raise CaptureHonestyError("BACKWARD_CLOCK_STEP", f"Negative timer delay: {delay_ms}")
        handle_id = self._next_id
        self._next_id += 1
        self._timers.append(
            _ScheduledTimer(
                handle_id=handle_id,
                deadline_ms=self._now_ms + int(delay_ms),
                callback=callback,
            )
        )
        return handle_id

    def cancel(self, handle_id: int) -> None:
        for t in self._timers:
            if t.handle_id == handle_id:
                t.cancelled = True
        self._timers = [t for t in self._timers if not t.cancelled]

    def cancel_all(self) -> int:
        count = len(self._timers)
        for t in self._timers:
            t.cancelled = True
        self._timers.clear()
        return count

    def pending_count(self) -> int:
        return len([t for t in self._timers if not t.cancelled])

    def is_quiescent(self) -> bool:
        return self.pending_count() == 0

    def _drain_until(self, target_ms: int, *, seek: bool = True) -> int:
        fired = 0
        while fired < self.MAX_CALLBACKS_PER_DRIVE:
            active = [t for t in self._timers if not t.cancelled and t.deadline_ms <= target_ms]
            if not active:
                break
            active.sort(key=lambda t: (t.deadline_ms, t.handle_id))
            timer = active[0]
            self._timers.remove(timer)
            if seek and timer.deadline_ms > self._now_ms:
                self._now_ms = timer.deadline_ms
            fired += 1
            timer.callback()
        remaining_due = [t for t in self._timers if not t.cancelled and t.deadline_ms <= target_ms]
        if remaining_due:
            raise RuntimeError(
                f"UiTestClock exceeded MAX_CALLBACKS_PER_DRIVE ({self.MAX_CALLBACKS_PER_DRIVE}) "
                f"while draining timers up to {target_ms}ms: {len(remaining_due)} due timer(s) remaining"
            )
        return fired

    def advance(self, delta_ms: int) -> int:
        if delta_ms < 0:
            raise CaptureHonestyError("BACKWARD_CLOCK_STEP", f"Cannot advance clock backwards by {delta_ms}ms")
        if self._driving:
            raise RuntimeError("a clock callback cannot drive its own clock")
        self._driving = True
        try:
            target = self._now_ms + int(delta_ms)
            self._drain_until(target, seek=True)
            self._now_ms = target
            return self._now_ms
        finally:
            self._driving = False

    def settle(self, max_budget_ms: int = 5000) -> int:
        if self._driving:
            raise RuntimeError("a clock callback cannot drive its own clock")
        self._driving = True
        try:
            start = self._now_ms
            limit = start + int(max_budget_ms)
            self._drain_until(limit, seek=True)
            if not self.is_quiescent() and limit > self._now_ms:
                self._now_ms = limit
            return self._now_ms - start
        finally:
            self._driving = False

    def film(self, duration_ms: int, step_ms: int, sample: Callable[[int, int], None]) -> list[int]:
        """Steps fixed virtual time `[0, step_ms, ..., duration_ms]` invoking `sample(elapsed_ms, now_ms)`."""
        if step_ms <= 0:
            raise ValueError("film step_ms must be positive")
        if duration_ms < 0:
            raise ValueError("film duration_ms must be non-negative")
        if self._driving:
            raise RuntimeError("a clock callback cannot drive its own clock")
        timestamps: list[int] = []
        self._driving = True
        try:
            self._drain_until(self._now_ms, seek=True)
            timestamps.append(0)
            sample(0, self._now_ms)
            elapsed = 0
            while elapsed < duration_ms:
                remaining = duration_ms - elapsed
                step = step_ms if step_ms < remaining else remaining
                target = self._now_ms + step
                self._drain_until(target, seek=True)
                self._now_ms = target
                elapsed += step
                timestamps.append(elapsed)
                sample(elapsed, self._now_ms)
            return timestamps
        finally:
            self._driving = False


class UiScopeManager:
    """Per-run isolated AppScope lifecycle manager: tracks subscriptions, tasks, and teardown drain."""

    def __init__(self, run_id: str) -> None:
        self.run_id = run_id
        self.phase: str = "Open"
        self._subscriptions: dict[int, Callable[[], None]] = {}
        self._pending_tasks: dict[int, Callable[[], None]] = {}
        self._next_handle: int = 1
        self.cancelled_tasks_on_close: int = 0
        self.closed_subscriptions_on_close: int = 0

    def register_subscription(self, unsubscribe: Callable[[], None]) -> int:
        if self.phase != "Open":
            raise RuntimeError(f"Scope {self.run_id} is {self.phase}; cannot register subscription")
        h = self._next_handle
        self._next_handle += 1
        self._subscriptions[h] = unsubscribe
        return h

    def register_task(self, cancel_fn: Callable[[], None]) -> int:
        if self.phase != "Open":
            raise RuntimeError(f"Scope {self.run_id} is {self.phase}; cannot register task")
        h = self._next_handle
        self._next_handle += 1
        self._pending_tasks[h] = cancel_fn
        return h

    def complete_task(self, handle: int) -> None:
        self._pending_tasks.pop(handle, None)

    def active_counts(self) -> dict[str, int]:
        return {
            "subscriptions": len(self._subscriptions),
            "pending_tasks": len(self._pending_tasks),
        }

    def drain_and_close(self, clock: UiTestClock) -> dict[str, Any]:
        self.phase = "Draining"
        for handle in list(self._pending_tasks.keys()):
            cancel_fn = self._pending_tasks.pop(handle)
            try:
                cancel_fn()
            finally:
                self.cancelled_tasks_on_close += 1
        for handle in list(self._subscriptions.keys()):
            unsub = self._subscriptions.pop(handle)
            try:
                unsub()
            finally:
                self.closed_subscriptions_on_close += 1
        cancelled_timers = clock.cancel_all()
        self.phase = "Quiet"
        return {
            "run_id": self.run_id,
            "phase": self.phase,
            "cancelled_tasks": self.cancelled_tasks_on_close,
            "closed_subscriptions": self.closed_subscriptions_on_close,
            "cancelled_timers": cancelled_timers,
            "quiescent": clock.is_quiescent() and len(self._pending_tasks) == 0 and len(self._subscriptions) == 0,
        }


@dataclasses.dataclass(frozen=True)
class FrameBarrierReceipt:
    build_identity: str
    instance_id: str
    state_revision: int
    frame_id: int
    ui_clock_ms: int
    capture_kind: str
    viewport: ViewportSpec
    unrendered_native_islands: tuple[NativeIslandHole, ...] = ()
    png_sha256: str | None = None
    png_bytes: bytes | None = None


class MountableTarget(Protocol):
    """Contract satisfied by components mounted via `t.mount(...)` and apps launched via `t.launch(...)`."""

    def state_revision(self) -> int: ...
    def semantic_nodes(self) -> list[SemanticNode]: ...
    def native_islands(self) -> list[NativeIslandHole]: ...
    def dispatch_click(self, node: SemanticNode) -> dict[str, Any]: ...
    def dispatch_input(self, node: SemanticNode, text: str) -> dict[str, Any]: ...
    def render_summary_lines(self) -> list[str]: ...
    def close(self) -> None: ...


# ---------------------------------------------------------------------------
# Deterministic pure-Python RGBA software-reference PNG renderer
# ---------------------------------------------------------------------------

def _png_chunk(tag: bytes, payload: bytes) -> bytes:
    crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
    return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)


def encode_rgba_png(width: int, height: int, rgba: bytearray) -> bytes:
    raw_rows = bytearray()
    stride = width * 4
    for y in range(height):
        raw_rows.append(0)  # Filter type 0 (None)
        raw_rows.extend(rgba[y * stride : (y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw_rows), level=6)
    return (
        b"\x89PNG\r\n\x1a\n"
        + _png_chunk(b"IHDR", ihdr)
        + _png_chunk(b"IDAT", idat)
        + _png_chunk(b"IEND", b"")
    )


def _fill_rect(
    buf: bytearray,
    img_w: int,
    img_h: int,
    x: int,
    y: int,
    w: int,
    h: int,
    color: tuple[int, int, int, int],
) -> None:
    x0 = max(0, min(img_w, int(x)))
    y0 = max(0, min(img_h, int(y)))
    x1 = max(0, min(img_w, int(x + w)))
    y1 = max(0, min(img_h, int(y + h)))
    if x1 <= x0 or y1 <= y0:
        return
    r, g, b, a = color
    row_bytes = bytes((r, g, b, a)) * (x1 - x0)
    for py in range(y0, y1):
        start = (py * img_w + x0) * 4
        buf[start : start + len(row_bytes)] = row_bytes


def _stroke_rect(
    buf: bytearray,
    img_w: int,
    img_h: int,
    x: int,
    y: int,
    w: int,
    h: int,
    color: tuple[int, int, int, int],
    thickness: int = 2,
) -> None:
    _fill_rect(buf, img_w, img_h, x, y, w, thickness, color)
    _fill_rect(buf, img_w, img_h, x, y + h - thickness, w, thickness, color)
    _fill_rect(buf, img_w, img_h, x, y, thickness, h, color)
    _fill_rect(buf, img_w, img_h, x + w - thickness, y, thickness, h, color)


def render_software_reference_png(
    viewport: ViewportSpec,
    nodes: list[SemanticNode],
    *,
    frame_id: int,
    state_revision: int,
    ui_clock_ms: int,
    native_islands: list[NativeIslandHole] | None = None,
) -> bytes:
    """Renders a crisp, deterministic software-reference RGBA PNG reflecting exact UI nodes,
    draft/committed/conflict states, focus, unrendered native island holes, and frame clock bar.
    """
    w = max(160, min(1920, int(viewport.width)))
    h = max(120, min(1080, int(viewport.height)))
    # Dark slate canvas background
    bg = bytes((18, 22, 32, 255))
    buf = bytearray(bg * (w * h))

    # Top header chrome bar
    _fill_rect(buf, w, h, 0, 0, w, 40, (28, 35, 50, 255))
    # Frame/clock progress strip in header so every frame/clock step is visually distinct
    progress_w = min(w - 32, 24 + ((ui_clock_ms // 10) % max(1, w - 64)))
    _fill_rect(buf, w, h, 16, 30, progress_w, 6, (88, 166, 255, 255))
    # State revision indicator dots
    for idx in range(min(12, max(1, state_revision))):
        _fill_rect(buf, w, h, 16 + idx * 14, 10, 10, 10, (63, 185, 80, 255))

    for node in nodes:
        nx, ny, nw, nh = node.bounds
        meta = node.metadata
        if node.role == "button":
            fill = (47, 129, 247, 255) if not node.disabled else (72, 79, 88, 255)
            border = (121, 192, 255, 255)
        elif node.role == "alert":
            fill = (185, 45, 55, 255) if node.value else (34, 41, 56, 255)
            border = (248, 81, 73, 255)
        elif node.role == "status":
            if "conflict" in node.value.lower() or "failed" in node.value.lower():
                fill = (165, 52, 48, 255)
            elif "saved" in node.value.lower() or "committed" in node.value.lower():
                fill = (35, 134, 54, 255)
            else:
                fill = (42, 52, 72, 255)
            border = (139, 148, 158, 255)
        elif node.role == "gridcell":
            if meta.get("conflict"):
                fill = (120, 36, 44, 255)
                border = (248, 81, 73, 255)
            elif meta.get("dirty"):
                fill = (110, 82, 24, 255)
                border = (210, 153, 34, 255)
            else:
                fill = (30, 38, 54, 255)
                border = (64, 78, 102, 255)
        else:
            fill = (36, 44, 62, 255)
            border = (84, 96, 120, 255)

        _fill_rect(buf, w, h, nx, ny, nw, nh, fill)
        _stroke_rect(buf, w, h, nx, ny, nw, nh, border, thickness=2)

        # Deterministic content hash glyph bars so text/value changes visibly alter the cell pixels
        digest = hashlib.sha256(f"{node.name}|{node.value}|{node.selected}".encode("utf-8")).digest()
        bar_max_w = max(8, nw - 16)
        for bi in range(min(4, max(1, (nh - 10) // 6))):
            bw = 8 + (digest[bi] % max(1, bar_max_w - 8))
            _fill_rect(buf, w, h, nx + 8, ny + 6 + bi * 6, bw, 3, (226, 232, 240, 255))

        if node.focused:
            _stroke_rect(buf, w, h, nx - 2, ny - 2, nw + 4, nh + 4, (255, 212, 59, 255), thickness=2)

    # Mark any unrendered native island holes with a magenta hatched alert box
    for hole in native_islands or []:
        if not hole.composited_by_host:
            hx, hy, hw, hh = hole.bounds
            _fill_rect(buf, w, h, hx, hy, hw, hh, (130, 24, 110, 255))
            _stroke_rect(buf, w, h, hx, hy, hw, hh, (255, 80, 220, 255), thickness=3)

    # Subtle bottom-right frame counter bar
    _fill_rect(buf, w, h, w - 120, h - 18, 104, 10, (48, 58, 78, 255))
    _fill_rect(buf, w, h, w - 118, h - 16, min(100, 6 + (frame_id % 16) * 6), 6, (163, 113, 247, 255))
    return encode_rgba_png(w, h, buf)


# ---------------------------------------------------------------------------
# UiTestContext (`t`): mount / launch / locate / interact / assert / report
# ---------------------------------------------------------------------------

class UiTestContext:
    """Isolated per-test execution harness (`t`) for `@ui_test` cases."""

    def __init__(
        self,
        test_name: str,
        *,
        output_root: str | pathlib.Path | None = None,
        source_revision: str = "HEAD",
        build_identity: str = "kova-ui-test-harness@v1",
        worktree_root: str | pathlib.Path | None = None,
        capture_kind: str = CaptureKind.SOFTWARE_REFERENCE,
        require_complete_frame: bool = True,
    ) -> None:
        self.test_name = test_name
        self.run_id = f"run-{test_name}-{secrets.token_hex(4)}"
        self.instance_id = f"inst-{secrets.token_hex(4)}"
        self.source_revision = source_revision
        self.build_identity = build_identity
        self.worktree_root = str(worktree_root or pathlib.Path.cwd())
        self.capture_kind = capture_kind
        self.require_complete_frame = require_complete_frame

        self._owns_temp_root = output_root is None
        base_out = pathlib.Path(output_root) if output_root is not None else pathlib.Path(
            tempfile.mkdtemp(prefix=f"kova_ui_test_{test_name}_")
        )
        self.output_dir = base_out / self.run_id
        self.output_dir.mkdir(parents=True, exist_ok=True)
        self.workspace_dir = self.output_dir / "workspace"
        self.workspace_dir.mkdir(parents=True, exist_ok=True)

        self.clock = UiTestClock(start_ms=0)
        self.scope = UiScopeManager(self.run_id)
        self.viewport = ViewportSpec()
        self.target: MountableTarget | None = None

        self.frame_id: int = 0
        self.action_seq: int = 0
        self.actions: list[ActionRecord] = []
        self.stage_latencies: list[StageLatencyRecord] = []
        self.assertions: list[dict[str, Any]] = []
        self.logs: list[str] = []
        self.diagnostics: list[dict[str, Any]] = []
        self.mutation_receipts: list[dict[str, Any]] = []
        self.last_frame_receipt: FrameBarrierReceipt | None = None
        self.teardown_summary: dict[str, Any] | None = None

        from tools.ui_test.report import UiTestReport

        self.report = UiTestReport(self)

    def mount(
        self,
        component_factory: Callable[..., MountableTarget],
        *,
        props: dict[str, Any] | None = None,
        data_provider: Any = None,
        viewport: ViewportSpec | None = None,
        capture_kind: str | None = None,
        require_complete_frame: bool | None = None,
    ) -> MountableTarget:
        """Mounts a generic component with explicit props, public DataProvider, and viewport."""
        if viewport is not None:
            self.viewport = viewport
        if capture_kind is not None:
            self.capture_kind = capture_kind
        if require_complete_frame is not None:
            self.require_complete_frame = require_complete_frame
        self.target = component_factory(
            props=props or {},
            data_provider=data_provider,
            viewport=self.viewport,
            clock=self.clock,
            scope=self.scope,
        )
        self.logs.append(f"mounted component={type(self.target).__name__} viewport={self.viewport}")
        self.wait_for_frame_barrier()
        return self.target

    def launch(
        self,
        app_launcher: Callable[..., MountableTarget],
        *,
        driver: Any = None,
        viewport: ViewportSpec | None = None,
        capture_kind: str | None = None,
        require_complete_frame: bool | None = None,
        **launcher_kwargs: Any,
    ) -> MountableTarget:
        """Reuses the application's own launch function in an isolated workspace with its own
        Core, Store, Controller, subscriptions, and UI.
        """
        if viewport is not None:
            self.viewport = viewport
        if capture_kind is not None:
            self.capture_kind = capture_kind
        if require_complete_frame is not None:
            self.require_complete_frame = require_complete_frame
        self.target = app_launcher(
            workspace_dir=self.workspace_dir,
            driver=driver,
            clock=self.clock,
            scope=self.scope,
            viewport=self.viewport,
            **launcher_kwargs,
        )
        self.logs.append(
            f"launched app={type(self.target).__name__} workspace={self.workspace_dir} driver={type(driver).__name__}"
        )
        self.wait_for_frame_barrier()
        return self.target

    def _require_target(self) -> MountableTarget:
        if self.target is None:
            raise RuntimeError("No component mounted or app launched; call t.mount(...) or t.launch(...) first")
        return self.target

    def locate(self, locator: SemanticLocator) -> SemanticNode:
        target = self._require_target()
        nodes = target.semantic_nodes()
        try:
            return resolve_locator(nodes, locator, frame_id=self.frame_id)
        except LocatorError as exc:
            self.diagnostics.append({"code": exc.code, "message": exc.message, "details": exc.details})
            raise

    def click(self, locator: SemanticLocator) -> dict[str, Any]:
        target = self._require_target()
        t0 = time.perf_counter()
        node = self.locate(locator)
        if node.disabled or not node.clickable:
            err = LocatorError(
                "LOCATOR_UNINTERACTABLE",
                f"Node {node.stable_key or node.name} is disabled or not clickable",
                details={"node": node.to_ax_dict()},
            )
            self.diagnostics.append({"code": err.code, "message": err.message, "details": err.details})
            raise err
        result = target.dispatch_click(node)
        self.frame_id += 1
        elapsed_ms = round((time.perf_counter() - t0) * 1000.0, 3)
        self.action_seq += 1
        self.actions.append(
            ActionRecord(
                seq=self.action_seq,
                action_kind="click",
                selector_or_target=locator.describe(),
                payload_summary=f"node={node.stable_key or node.name}",
                outcome="delivered",
                frame_id_after=self.frame_id,
                duration_ms=elapsed_ms,
            )
        )
        self.stage_latencies.append(
            StageLatencyRecord(
                trace_kind="input_to_image",
                step_id=f"click_{self.action_seq}",
                build_identity=self.build_identity,
                code_epoch=1,
                frame_id=self.frame_id,
                status="ok",
                fallback_strategy="none",
                compile_ms=0.0,
                publish_ms=elapsed_ms,
                capture_ms=0.1,
                total_ms=elapsed_ms + 0.1,
            )
        )
        return result

    def fill(self, locator: SemanticLocator, text: str) -> dict[str, Any]:
        target = self._require_target()
        t0 = time.perf_counter()
        node = self.locate(locator)
        if node.disabled:
            err = LocatorError(
                "LOCATOR_DISABLED",
                f"Node {node.stable_key or node.name} is disabled",
                details={"node": node.to_ax_dict()},
            )
            self.diagnostics.append({"code": err.code, "message": err.message, "details": err.details})
            raise err
        result = target.dispatch_input(node, text)
        self.frame_id += 1
        elapsed_ms = round((time.perf_counter() - t0) * 1000.0, 3)
        self.action_seq += 1
        self.actions.append(
            ActionRecord(
                seq=self.action_seq,
                action_kind="fill",
                selector_or_target=locator.describe(),
                payload_summary=f"value={text!r}",
                outcome="delivered",
                frame_id_after=self.frame_id,
                duration_ms=elapsed_ms,
            )
        )
        return result

    def wait_for_frame_barrier(
        self,
        *,
        min_frame_id: int | None = None,
        capture_pixels: bool | None = None,
        require_complete_frame: bool | None = None,
    ) -> FrameBarrierReceipt:
        """Waits for the next committed frame barrier and verifies capture provenance honesty."""
        target = self._require_target()
        self.frame_id += 1
        if min_frame_id is not None and self.frame_id < min_frame_id:
            self.frame_id = min_frame_id

        islands = tuple(target.native_islands())
        unrendered = tuple(i for i in islands if not i.composited_by_host)
        req_complete = self.require_complete_frame if require_complete_frame is None else require_complete_frame
        want_pixels = (self.capture_kind != CaptureKind.SIM_SEMANTIC_ONLY) if capture_pixels is None else capture_pixels

        if self.capture_kind == CaptureKind.SIM_SEMANTIC_ONLY and want_pixels:
            err = CaptureHonestyError(
                "SEMANTIC_ONLY_HAS_NO_PIXELS",
                "CaptureKind=SimSemanticOnly provides semantic evidence only and cannot produce PNG pixels.",
                details={"frame_id": self.frame_id, "capture_kind": self.capture_kind},
            )
            self.diagnostics.append({"code": err.code, "message": err.message, "details": err.details})
            raise err

        if req_complete and len(unrendered) > 0:
            err = CaptureHonestyError(
                "UNRENDERED_NATIVE_ISLANDS_FORBID_COMPLETE_FRAME",
                f"Hybrid frame {self.frame_id} has {len(unrendered)} unrendered native island(s) while complete frame is required.",
                details={
                    "frame_id": self.frame_id,
                    "unrendered_native_islands": [dataclasses.asdict(u) for u in unrendered],
                },
            )
            self.diagnostics.append({"code": err.code, "message": err.message, "details": err.details})
            raise err

        png_bytes: bytes | None = None
        png_sha: str | None = None
        if want_pixels:
            png_bytes = render_software_reference_png(
                self.viewport,
                target.semantic_nodes(),
                frame_id=self.frame_id,
                state_revision=target.state_revision(),
                ui_clock_ms=self.clock.now_ms(),
                native_islands=list(islands),
            )
            png_sha = hashlib.sha256(png_bytes).hexdigest()

        receipt = FrameBarrierReceipt(
            build_identity=self.build_identity,
            instance_id=self.instance_id,
            state_revision=target.state_revision(),
            frame_id=self.frame_id,
            ui_clock_ms=self.clock.now_ms(),
            capture_kind=self.capture_kind,
            viewport=self.viewport,
            unrendered_native_islands=unrendered,
            png_sha256=png_sha,
            png_bytes=png_bytes,
        )
        self.last_frame_receipt = receipt
        return receipt

    def assert_node_value(self, locator: SemanticLocator, expected: str, *, label: str = "") -> None:
        node = self.locate(locator)
        ok = node.value == expected
        record = {
            "assertion": label or f"node_value({locator.describe()})",
            "expected": expected,
            "actual": node.value,
            "frame_id": self.frame_id,
            "passed": ok,
        }
        self.assertions.append(record)
        if not ok:
            raise AssertionError(
                f"Assertion failed ({record['assertion']}): expected={expected!r}, actual={node.value!r} at frame {self.frame_id}"
            )

    def assert_true(self, condition: bool, message: str, *, details: dict[str, Any] | None = None) -> None:
        record = {
            "assertion": message,
            "passed": bool(condition),
            "frame_id": self.frame_id,
            "details": details or {},
        }
        self.assertions.append(record)
        if not condition:
            raise AssertionError(f"Assertion failed: {message} (details={details or {}})")

    def build_evidence_identity(self) -> EvidenceIdentity:
        target = self.target
        state_rev = target.state_revision() if target is not None else 0
        return EvidenceIdentity(
            worktree_id=self.run_id,
            worktree_root=self.worktree_root,
            application_run_id=self.run_id,
            source_revision=self.source_revision,
            build_identity=self.build_identity,
            code_epoch=1,
            state_revision=state_rev,
            target_id=self.instance_id,
            cdp_session_id=f"ui-test-{self.instance_id}",
            frame_id=self.frame_id,
            fixture_id=self.test_name,
        )

    def build_environment_fingerprint(self) -> EnvironmentFingerprint:
        return EnvironmentFingerprint.capture_current(
            backend=f"ui_test_{self.capture_kind.lower()}",
            graphics_session="headless_deterministic",
            device_scale_factor=self.viewport.scale_factor,
            client_version="KovaUiTestHarness@1.0.0",
        )

    def close(self) -> dict[str, Any]:
        if self.target is not None:
            try:
                self.target.close()
            except Exception as exc:
                self.logs.append(f"target.close error: {exc}")
        self.teardown_summary = self.scope.drain_and_close(self.clock)
        return self.teardown_summary

    def cleanup_temp(self) -> None:
        if self._owns_temp_root and self.output_dir.parent.exists():
            shutil.rmtree(self.output_dir.parent, ignore_errors=True)

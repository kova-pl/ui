#!/usr/bin/env python3
"""KOV-624 (UI F5): ADR-Governed Page Rebuild & Keyed Widget Incremental Refresh Engine.

Implements ADR-UIR-10 refresh routing on live Linux GTK3/X11 (`DISPLAY=:1`):
  1. Separates `loader_mechanism` from `refresh_strategy`; enforces ADR-UIR-10 gate blocking
     dynamic ABI function hot-patching (`enable_function_patch=True`) while `UIR-05` (`KOV-630`)
     is unapproved, routing function/callback edits through conservative module reload + derived
     value invalidation instead.
  2. Matches reusable widgets strictly by `(stable_key, widget_type, schema_version)` — NEVER by
     child array index, memory address, or source file line number!
  3. Unrelated edits (e.g. button copy/style change, sibling insertion, or list reorder shifting
     indices and line numbers) preserve live text input `value`, `selection_range`, and viewport
     `scroll_y` untouched, while callback/derived-function edits force recomputation of dependent
     derived values!
  4. StateSchema or initializer changes route deterministically to clean restart fallback (`state_reset=True`).
  5. Connects every refresh commit to `FrameObservationBarrier` (`KOV-617`) and supports independent
     clean cold-start re-verification.
"""

from __future__ import annotations

import copy
import dataclasses
import hashlib
import time
from typing import Any, Callable

import gi  # type: ignore

gi.require_version("Gdk", "3.0")
gi.require_version("Gtk", "3.0")
from gi.repository import Gdk, Gtk  # type: ignore
from PIL import Image

from tools.ui_cdp_server.capture_adapter import CaptureFrameBuffer, NativeCaptureAdapter
from tools.ui_cdp_server.cdp_server import NativeCdpServer
from tools.ui_cdp_server.client_compat_facade import ClientCompatFacade
from tools.ui_cdp_server.dom_ax_adapter import DomAxAdapter
from tools.ui_cdp_server.frame_barrier import FrameObservationBarrier
from tools.ui_cdp_server.input_adapter import TargetedInputAdapter

EDIT_KINDS = frozenset(
    {
        "copy_or_style",
        "structure_keyed",
        "callback_or_derived_fn",
        "state_schema_change",
        "initializer_change",
    }
)


@dataclasses.dataclass(frozen=True)
class WidgetSpec:
    stable_key: str
    widget_type: str  # "button" | "textbox" | "summary_banner"
    schema_version: int
    label_or_placeholder: str
    style_bg_hex: str
    bounds: dict[str, float]
    source_file: str
    source_line: int  # May shift arbitrarily across edits; NEVER used as reconciliation key!


@dataclasses.dataclass
class LiveWidgetInstance:
    stable_key: str
    widget_type: str
    schema_version: int
    backend_node_id: int
    gtk_widget: Any
    label: str
    style_bg_hex: str
    text_value: str = ""
    selection_range: tuple[int, int] = (0, 0)
    patch_count: int = 0


@dataclasses.dataclass(frozen=True)
class SceneRevisionSpec:
    build_identity: str
    source_revision: str
    code_epoch: int
    edit_kind: str
    state_schema_version: int
    initializer_seed: dict[str, Any]
    widgets: list[WidgetSpec]
    derived_fn: Callable[[dict[str, Any]], str]
    request_dynamic_function_patch: bool = False


def _pump(rounds: int = 6) -> None:
    for _ in range(rounds):
        while Gtk.events_pending():
            Gtk.main_iteration_do(False)
        time.sleep(0.002)


class IncrementalRefreshHost:
    """Native GTK3/X11 host executing ADR-UIR-10 keyed incremental refresh & conservative fallbacks."""

    def __init__(
        self,
        worktree_id: str,
        initial_spec: SceneRevisionSpec,
        *,
        uir05_function_patch_approved: bool = False,
        width: int = 360,
        height: int = 240,
    ) -> None:
        Gtk.init([])
        self.worktree_id = worktree_id
        self.uir05_approved = uir05_function_patch_approved
        self.width = width
        self.height = height
        self.active_spec = initial_spec
        self.business_state: dict[str, Any] = copy.deepcopy(initial_spec.initializer_seed)
        self.derived_cache: dict[str, str] = {}
        self.live_widgets_by_key: dict[str, LiveWidgetInstance] = {}
        self.retired_widget_keys_log: list[str] = []

        self._win = Gtk.Window(title=f"F5 Refresh Host [{initial_spec.build_identity}]")
        self._win.set_decorated(False)
        self._win.set_accept_focus(False)
        self._win.set_focus_on_map(False)
        self._win.set_default_size(width, height)
        self._win.set_size_request(width, height)
        self._vbox = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
        self._win.add(self._vbox)
        self._win.show_all()
        _pump(8)

        self.server = NativeCdpServer(application_run_id="run_f5_refresh_01")
        self.dom_ax = DomAxAdapter(worktree_id, initial_spec.source_revision, initial_spec.build_identity)
        self.input_adapter = TargetedInputAdapter(self.dom_ax)
        self.capture_adapter = NativeCaptureAdapter(
            self.server.application_run_id,
            "linux_gtk3_x11",
            "window",
            self._readback,
        )
        self.compat_facade = ClientCompatFacade(self.server, self.dom_ax, self.input_adapter)
        self.barrier = FrameObservationBarrier()

        self.dom_ax.attach_to_server(self.server)
        self.input_adapter.attach_to_server(self.server)
        self.capture_adapter.attach_to_server(self.server)
        self.compat_facade.attach()
        self.barrier.attach_to_server(self.server)

        self.target_id = self.server.add_target("F5 Main Scene")
        self._root_bid = self.dom_ax.mount_node(
            self.target_id,
            "tpl_f5_root",
            "key_root",
            "gtk_vbox_root",
            "group",
            "F5 Scene Root",
            {"x": 0.0, "y": 0.0, "width": float(width), "height": float(height)},
            file="examples/f5_scene.kova",
            line=1,
            column=1,
        )
        self._reconcile_widgets(initial_spec, force_recompute_derived=True, reset_all_instances=True)
        self._publish_frame_to_barrier(initial_spec)

    def _compute_derived_summary(self, spec: SceneRevisionSpec, *, invalidate: bool) -> tuple[str, bool]:
        if invalidate or "summary_text" not in self.derived_cache:
            self.derived_cache["summary_text"] = spec.derived_fn(self.business_state)
            return self.derived_cache["summary_text"], True
        return self.derived_cache["summary_text"], False

    def _readback(self, _tid: str) -> CaptureFrameBuffer | None:
        _pump(3)
        gdk_win = self._win.get_window()
        if gdk_win is None:
            return None
        pb = Gdk.pixbuf_get_from_window(gdk_win, 0, 0, self.width, self.height)
        if pb is None:
            return None
        mode = "RGBA" if pb.get_n_channels() == 4 else "RGB"
        img = Image.frombytes(mode, (pb.get_width(), pb.get_height()), pb.get_pixels(), "raw", mode, pb.get_rowstride(), 1)
        sx, sy = self.input_adapter._scroll_by_target.get(self.target_id, (0.0, 0.0))
        return CaptureFrameBuffer(width=self.width, height=self.height, rgb_bytes=img.convert("RGB").tobytes(), scroll_x=sx, scroll_y=sy)

    def _publish_frame_to_barrier(self, spec: SceneRevisionSpec) -> tuple[int, str]:
        self._win.queue_draw()
        _pump(6)
        self.capture_adapter.advance_state(code_epoch=spec.code_epoch)
        fb = self._readback(self.target_id)
        sha = hashlib.sha256(fb.rgb_bytes).hexdigest() if fb else ""
        self.barrier.register_build_ready(spec.build_identity, spec.source_revision, spec.code_epoch, is_checkpoint=True)
        self.barrier.mark_code_published(spec.build_identity)
        rec = self.barrier.mark_frame_ready(spec.build_identity, spec.code_epoch, spec.code_epoch, sha)
        return int(rec.frame_id or spec.code_epoch), sha

    def set_user_text_and_selection(self, stable_key: str, text: str, sel_start: int, sel_end: int) -> None:
        inst = self.live_widgets_by_key[stable_key]
        assert inst.widget_type == "textbox"
        inst.text_value = text
        inst.selection_range = (sel_start, sel_end)
        inst.gtk_widget.set_text(text)
        node = self.dom_ax.get_node(inst.backend_node_id)
        if node is not None:
            node.value = text
        self.business_state["draft"] = text
        _pump(3)

    def _reconcile_widgets(
        self,
        spec: SceneRevisionSpec,
        *,
        force_recompute_derived: bool,
        reset_all_instances: bool,
    ) -> dict[str, Any]:
        summary_val, derived_recomputed = self._compute_derived_summary(spec, invalidate=force_recompute_derived)
        self.dom_ax.advance_revision(spec.source_revision, spec.build_identity)

        if reset_all_instances:
            for old_key, old_inst in list(self.live_widgets_by_key.items()):
                self.dom_ax.unmount_node(old_inst.backend_node_id)
                self._vbox.remove(old_inst.gtk_widget)
                self.retired_widget_keys_log.append(old_key)
            self.live_widgets_by_key.clear()

        next_keys = {w.stable_key for w in spec.widgets}
        # Retire removed or type/schema-mismatched widgets
        for existing_key in list(self.live_widgets_by_key.keys()):
            if existing_key not in next_keys:
                old_inst = self.live_widgets_by_key.pop(existing_key)
                self.dom_ax.unmount_node(old_inst.backend_node_id)
                self._vbox.remove(old_inst.gtk_widget)
                self.retired_widget_keys_log.append(existing_key)

        reused_keys: list[str] = []
        patched_keys: list[str] = []
        mounted_keys: list[str] = []
        ordered_children_bids: list[int] = []

        for idx, w in enumerate(spec.widgets):
            effective_label = summary_val if w.widget_type == "summary_banner" else w.label_or_placeholder
            existing = self.live_widgets_by_key.get(w.stable_key)
            can_reuse = (
                existing is not None
                and existing.widget_type == w.widget_type
                and existing.schema_version == w.schema_version
            )
            if existing is not None and not can_reuse:
                self.dom_ax.unmount_node(existing.backend_node_id)
                self._vbox.remove(existing.gtk_widget)
                self.live_widgets_by_key.pop(w.stable_key, None)
                self.retired_widget_keys_log.append(w.stable_key)
                existing = None

            if existing is not None:
                reused_keys.append(w.stable_key)
                changed = (
                    existing.label != effective_label
                    or existing.style_bg_hex != w.style_bg_hex
                    or self.dom_ax.get_node(existing.backend_node_id).bounds != w.bounds  # type: ignore[union-attr]
                )
                if changed:
                    existing.label = effective_label
                    existing.style_bg_hex = w.style_bg_hex
                    existing.patch_count += 1
                    patched_keys.append(w.stable_key)
                    if w.widget_type in ("button", "summary_banner"):
                        existing.gtk_widget.set_label(f"{effective_label} [{w.style_bg_hex}]")
                    node = self.dom_ax.get_node(existing.backend_node_id)
                    if node is not None:
                        node.name = effective_label
                        node.bounds = dict(w.bounds)
                # Notice: for reused textbox, existing.text_value & existing.selection_range are NEVER overwritten!
                self._vbox.reorder_child(existing.gtk_widget, idx)
                ordered_children_bids.append(existing.backend_node_id)
            else:
                role = "textbox" if w.widget_type == "textbox" else ("button" if w.widget_type == "button" else "heading")
                if w.widget_type == "textbox":
                    gtk_w: Any = Gtk.Entry()
                    init_txt = str(self.business_state.get("draft", ""))
                    gtk_w.set_text(init_txt)
                elif w.widget_type == "button":
                    gtk_w = Gtk.Button(label=f"{effective_label} [{w.style_bg_hex}]")
                    init_txt = ""
                else:
                    gtk_w = Gtk.Label(label=f"{effective_label} [{w.style_bg_hex}]")
                    init_txt = ""
                self._vbox.pack_start(gtk_w, False, False, 4)
                self._vbox.reorder_child(gtk_w, idx)
                gtk_w.show()

                bid = self.dom_ax.mount_node(
                    self.target_id,
                    f"tpl_{w.widget_type}",
                    w.stable_key,
                    f"gtk_{w.stable_key}",
                    role,
                    effective_label,
                    dict(w.bounds),
                    value=init_txt,
                    z_index=2,
                    parent_id=self._root_bid,
                    file=w.source_file,
                    line=w.source_line,
                    column=1,
                )
                inst = LiveWidgetInstance(
                    stable_key=w.stable_key,
                    widget_type=w.widget_type,
                    schema_version=w.schema_version,
                    backend_node_id=bid,
                    gtk_widget=gtk_w,
                    label=effective_label,
                    style_bg_hex=w.style_bg_hex,
                    text_value=init_txt,
                    selection_range=(0, 0),
                )
                self.live_widgets_by_key[w.stable_key] = inst
                mounted_keys.append(w.stable_key)
                ordered_children_bids.append(bid)

        self.dom_ax.reorder_children(self._root_bid, ordered_children_bids)
        self.compat_facade.notify_document_updated(self.target_id)
        return {
            "reused_keys": reused_keys,
            "patched_keys": patched_keys,
            "mounted_keys": mounted_keys,
            "derived_recomputed": derived_recomputed,
        }

    def apply_edit(self, candidate: SceneRevisionSpec) -> dict[str, Any]:
        assert candidate.edit_kind in EDIT_KINDS, f"Unsupported edit_kind: {candidate.edit_kind}"

        # Gate 1: ADR-UIR-10 blocks dynamic function hot-patching until UIR-05 passes
        if candidate.request_dynamic_function_patch and not self.uir05_approved:
            return {
                "status": "rejected_unapproved_function_patch",
                "loader_mechanism": "rejected_uir05_unapproved",
                "actual_strategy": "none_active_build_preserved",
                "state_reset": False,
                "active_build_identity": self.active_spec.build_identity,
            }

        # Gate 2: Copy/style or keyed structural change -> WidgetIncrementalPatch (preserves text, selection, scroll)
        if (
            candidate.edit_kind in ("copy_or_style", "structure_keyed")
            and candidate.state_schema_version == self.active_spec.state_schema_version
        ):
            rec = self._reconcile_widgets(candidate, force_recompute_derived=False, reset_all_instances=False)
            self.active_spec = candidate
            fid, sha = self._publish_frame_to_barrier(candidate)
            return {
                "status": "ok",
                "loader_mechanism": "conservative_module_reload",
                "actual_strategy": "widget_incremental_patch",
                "state_reset": False,
                "reused_keys": rec["reused_keys"],
                "patched_keys": rec["patched_keys"],
                "mounted_keys": rec["mounted_keys"],
                "derived_recomputed": rec["derived_recomputed"],
                "frame_id": fid,
                "png_sha256": sha,
            }

        # Gate 3: Callback or derived function change -> Conservative module reload + invalidate derived cache + recompute UI
        if (
            candidate.edit_kind == "callback_or_derived_fn"
            and candidate.state_schema_version == self.active_spec.state_schema_version
        ):
            self.derived_cache.clear()
            rec = self._reconcile_widgets(candidate, force_recompute_derived=True, reset_all_instances=False)
            self.active_spec = candidate
            fid, sha = self._publish_frame_to_barrier(candidate)
            return {
                "status": "ok",
                "loader_mechanism": "conservative_module_reload",
                "actual_strategy": "page_rebuild_preserve_model_recompute_derived",
                "state_reset": False,
                "reused_keys": rec["reused_keys"],
                "patched_keys": rec["patched_keys"],
                "derived_recomputed": True,
                "frame_id": fid,
                "png_sha256": sha,
            }

        # Gate 4: StateSchema or initializer change -> Conservative clean reset fallback (explicit state_reset=True)
        self.business_state = copy.deepcopy(candidate.initializer_seed)
        self.derived_cache.clear()
        self.input_adapter.set_scroll(self.target_id, 0.0, 0.0)
        rec = self._reconcile_widgets(candidate, force_recompute_derived=True, reset_all_instances=True)
        self.active_spec = candidate
        fid, sha = self._publish_frame_to_barrier(candidate)
        return {
            "status": "ok",
            "loader_mechanism": "clean_restart_fallback",
            "actual_strategy": "clean_reset_rebuild",
            "state_reset": True,
            "reused_keys": rec["reused_keys"],
            "mounted_keys": rec["mounted_keys"],
            "derived_recomputed": True,
            "frame_id": fid,
            "png_sha256": sha,
        }

    def verify_clean_cold_start(self, spec: SceneRevisionSpec) -> dict[str, Any]:
        """Spawns an independent clean host instance on `spec` to verify cold-start parity."""
        cold_host = IncrementalRefreshHost(self.worktree_id, spec, uir05_function_patch_approved=self.uir05_approved)
        try:
            fb = cold_host._readback(cold_host.target_id)
            assert fb is not None
            return {
                "cold_start_ok": True,
                "build_identity": spec.build_identity,
                "summary_banner": cold_host.derived_cache.get("summary_text", ""),
                "png_sha256": hashlib.sha256(fb.rgb_bytes).hexdigest(),
            }
        finally:
            cold_host.close()

    def close(self) -> None:
        self.server.close()
        self._win.destroy()
        _pump(4)

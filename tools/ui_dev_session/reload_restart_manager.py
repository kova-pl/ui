#!/usr/bin/env python3
"""KOV-618 (UI F3): Deterministic Page.reload, Clean Restart, Fixture Entry & LKG Recovery Baseline.

Guarantees:
  1. Page.reload has fixed conservative semantics: re-enters active business Fixture + route on current build,
     retires old DOM/RemoteObject handles, resets in-app business & transient state to fixture seed (`state_reset=True`),
     and NEVER claims rollback of committed external network/DB side effects (`external_side_effects_rolled_back=False`).
  2. Separate `dev_preserve_refresh` path preserves `StateSchema`-compatible business state across compatible builds,
     leaves active build untouched on compile/validation failure, and refuses silent state loss when schema/initializer
     changes unless `allow_explicit_reset=True`.
  3. Explicit `clean_restart` spawns a brand-new `application_run_id`, `target_id`, and CDP server within the SAME
     `worktree_id` (refusing cross-worktree artifacts), invalidating all prior run/target/session/node handles;
     if the new build crashes on startup, records structured diagnostics and falls back to Last-Known-Good (LKG)
     with `state_reset=True`.
"""

from __future__ import annotations

import copy
import dataclasses
import hashlib
import os
import pathlib
import secrets
import time
from typing import Any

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
from tools.ui_dev_session.launcher import compute_worktree_id


@dataclasses.dataclass(frozen=True)
class FixtureSpec:
    fixture_id: str
    entry_route: str
    worktree_root: str
    state_schema_version: int
    initial_business_state: dict[str, Any]
    window_title: str = "KovaUI Fixture Host"


@dataclasses.dataclass(frozen=True)
class BuildArtifactSpec:
    build_identity: str
    source_revision: str
    worktree_root: str
    code_epoch: int
    state_schema_version: int = 1
    compile_ok: bool = True
    compile_diagnostic: str = ""
    supports_hot_preserve: bool = True
    startup_ok: bool = True
    startup_diagnostic: str = ""
    button_prefix: str = "Action"


def _pump_gtk(rounds: int = 8) -> None:
    for _ in range(rounds):
        while Gtk.events_pending():
            Gtk.main_iteration_do(False)
        time.sleep(0.003)


class _LiveGtkHostRuntime:
    """One isolated native GTK3/X11 window + CDP server instance for a specific run_id."""

    def __init__(
        self,
        worktree_id: str,
        build: BuildArtifactSpec,
        fixture: FixtureSpec,
        business_state: dict[str, Any],
        width: int = 340,
        height: int = 240,
    ) -> None:
        self.application_run_id = f"run_{secrets.token_hex(6)}"
        self.worktree_id = worktree_id
        self.build = build
        self.fixture = fixture
        self.business_state = copy.deepcopy(business_state)
        self.transient_ime_preedit: str = ""
        self.width = width
        self.height = height

        self._win = Gtk.Window(title=f"{fixture.window_title} [{build.build_identity}]")
        self._win.set_decorated(False)
        self._win.set_resizable(False)
        self._win.set_default_size(width, height)
        self._win.set_size_request(width, height)
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=6)
        self._route_lbl = Gtk.Label(label="")
        self._btn = Gtk.Button(label="")
        self._entry = Gtk.Entry()
        self._modal_lbl = Gtk.Label(label="")
        box.pack_start(self._route_lbl, False, False, 4)
        box.pack_start(self._btn, False, False, 4)
        box.pack_start(self._entry, False, False, 4)
        box.pack_start(self._modal_lbl, False, False, 4)
        self._win.add(box)
        self._win.show_all()
        _pump_gtk(10)

        self.server = NativeCdpServer(application_run_id=self.application_run_id)
        self.dom_ax = DomAxAdapter(worktree_id, build.source_revision, build.build_identity)
        self.input_adapter = TargetedInputAdapter(self.dom_ax)
        self.capture_adapter = NativeCaptureAdapter(
            application_run_id=self.application_run_id,
            backend="linux_gtk3_x11",
            capture_scope="window",
            readback_fn=self._readback,
        )
        self.compat_facade = ClientCompatFacade(self.server, self.dom_ax, self.input_adapter)
        self.barrier = FrameObservationBarrier()

        self.dom_ax.attach_to_server(self.server)
        self.input_adapter.attach_to_server(self.server)
        self.capture_adapter.attach_to_server(self.server)
        self.compat_facade.attach()
        self.barrier.attach_to_server(self.server)

        self.target_id = self.server.add_target(f"{fixture.fixture_id}@{fixture.entry_route}")
        self.node_ids: dict[str, int] = {}
        self.remount_scene(cancel_gestures=True)

    def _sync_gtk_widgets(self) -> None:
        cnt = int(self.business_state.get("count", 0))
        draft = str(self.business_state.get("draft_text", ""))
        modal_open = bool(self.business_state.get("modal_open", False))
        self._route_lbl.set_text(f"{self.fixture.fixture_id}:{self.fixture.entry_route}:{self.build.build_identity}")
        self._btn.set_label(f"{self.build.button_prefix} ({cnt})")
        self._entry.set_text(draft)
        self._modal_lbl.set_text("MODAL_OPEN" if modal_open else "MODAL_CLOSED")
        self._win.queue_draw()
        _pump_gtk(6)

    def _readback(self, _tid: str) -> CaptureFrameBuffer | None:
        _pump_gtk(2)
        gdk_win = self._win.get_window()
        if gdk_win is None:
            return None
        pb = Gdk.pixbuf_get_from_window(gdk_win, 0, 0, self.width, self.height)
        if pb is None:
            return None
        mode = "RGBA" if pb.get_n_channels() == 4 else "RGB"
        img = Image.frombytes(mode, (pb.get_width(), pb.get_height()), pb.get_pixels(), "raw", mode, pb.get_rowstride(), 1)
        sx, sy = self.input_adapter._scroll_by_target.get(self.target_id, (0.0, 0.0))
        return CaptureFrameBuffer(
            width=self.width,
            height=self.height,
            rgb_bytes=img.convert("RGB").tobytes(),
            scroll_x=sx,
            scroll_y=sy,
        )

    def remount_scene(self, *, cancel_gestures: bool = True, preserve_focus_template: str | None = None) -> None:
        if preserve_focus_template is None:
            for existing in self.dom_ax.list_target_nodes(self.target_id):
                if existing.focused:
                    preserve_focus_template = existing.template_id
                    break
        for old_node in list(self.dom_ax.list_target_nodes(self.target_id)):
            if self.dom_ax.get_node(old_node.backend_node_id) is not None:
                self.dom_ax.unmount_node(old_node.backend_node_id)
        if cancel_gestures:
            self.input_adapter.cancel_all_gestures(self.target_id)
        self.dom_ax.advance_revision(self.build.source_revision, self.build.build_identity)

        cnt = int(self.business_state.get("count", 0))
        draft = str(self.business_state.get("draft_text", ""))
        modal_open = bool(self.business_state.get("modal_open", False))

        root_id = self.dom_ax.mount_node(
            self.target_id,
            "tpl_scene_root",
            "inst_root",
            "gtk_box_0",
            "group",
            f"Scene {self.fixture.fixture_id}",
            {"x": 0.0, "y": 0.0, "width": float(self.width), "height": float(self.height)},
            file="examples/fixture_scene.kova",
            line=10,
            column=1,
        )
        btn_id = self.dom_ax.mount_node(
            self.target_id,
            "tpl_primary_btn",
            "inst_primary_btn",
            "gtk_btn_1",
            "button",
            f"{self.build.button_prefix} ({cnt})",
            {"x": 20.0, "y": 36.0, "width": 180.0, "height": 40.0},
            focused=(preserve_focus_template == "tpl_primary_btn"),
            z_index=2,
            parent_id=root_id,
            file="examples/fixture_scene.kova",
            line=18,
            column=3,
        )
        inp_id = self.dom_ax.mount_node(
            self.target_id,
            "tpl_draft_input",
            "inst_draft_input",
            "gtk_entry_2",
            "textbox",
            "Draft Input",
            {"x": 20.0, "y": 90.0, "width": 240.0, "height": 36.0},
            value=draft,
            focused=(preserve_focus_template == "tpl_draft_input"),
            z_index=2,
            parent_id=root_id,
            file="examples/fixture_scene.kova",
            line=26,
            column=3,
        )
        modal_btn_id = self.dom_ax.mount_node(
            self.target_id,
            "tpl_toggle_modal",
            "inst_toggle_modal",
            "gtk_btn_3",
            "button",
            "Close Modal" if modal_open else "Open Modal",
            {"x": 20.0, "y": 140.0, "width": 150.0, "height": 34.0},
            focused=(preserve_focus_template == "tpl_toggle_modal"),
            z_index=2,
            parent_id=root_id,
            file="examples/fixture_scene.kova",
            line=34,
            column=3,
        )
        self.node_ids = {"root": root_id, "btn": btn_id, "input": inp_id, "modal_toggle": modal_btn_id}
        if modal_open:
            dlg_id = self.dom_ax.mount_node(
                self.target_id,
                "tpl_confirm_dialog",
                "inst_confirm_dialog",
                "gtk_dlg_4",
                "dialog",
                "Confirm Dialog",
                {"x": 40.0, "y": 180.0, "width": 240.0, "height": 52.0},
                z_index=10,
                parent_id=root_id,
                file="examples/fixture_scene.kova",
                line=42,
                column=5,
            )
            self.node_ids["dialog"] = dlg_id

        def _on_btn(_n: Any) -> None:
            self.business_state["count"] = int(self.business_state.get("count", 0)) + 1
            node = self.dom_ax.get_node(btn_id)
            if node is not None:
                node.name = f"{self.build.button_prefix} ({self.business_state['count']})"
            self._sync_gtk_widgets()
            self.capture_adapter.advance_state(code_epoch=self.build.code_epoch)

        def _on_text(n: Any, _txt: str) -> None:
            self.business_state["draft_text"] = n.value
            self._sync_gtk_widgets()
            self.capture_adapter.advance_state(code_epoch=self.build.code_epoch)

        def _on_modal(_n: Any) -> None:
            self.business_state["modal_open"] = not bool(self.business_state.get("modal_open", False))
            self.remount_scene(cancel_gestures=False)

        self.input_adapter.on_click(btn_id, _on_btn)
        self.input_adapter.on_text(inp_id, _on_text)
        self.input_adapter.on_click(modal_btn_id, _on_modal)

        self._sync_gtk_widgets()
        self.capture_adapter.advance_state(code_epoch=self.build.code_epoch)
        self.compat_facade.notify_document_updated(self.target_id)
        fb = self._readback(self.target_id)
        sha = hashlib.sha256(fb.rgb_bytes).hexdigest() if fb else ""
        self.barrier.register_build_ready(
            self.build.build_identity,
            self.build.source_revision,
            self.build.code_epoch,
            is_checkpoint=True,
        )
        self.barrier.mark_code_published(self.build.build_identity)
        self.barrier.mark_frame_ready(self.build.build_identity, self.build.code_epoch, self.build.code_epoch, sha)

    def shutdown(self) -> None:
        self.server.close()
        self._win.destroy()
        _pump_gtk(4)


class ReloadRestartManager:
    """Manages fixture boot, Page.reload, dev state-preserving refresh, clean restart & LKG fallback."""

    def __init__(self, worktree_root: str | pathlib.Path) -> None:
        Gtk.init([])
        self.worktree_root = os.path.realpath(str(worktree_root))
        self.worktree_id = compute_worktree_id(self.worktree_root)
        self.fixtures: dict[str, FixtureSpec] = {}
        self.committed_external_side_effects: list[dict[str, Any]] = []
        self.last_known_good_build: BuildArtifactSpec | None = None
        self.active_runtime: _LiveGtkHostRuntime | None = None

    def register_fixture(self, spec: FixtureSpec) -> None:
        if compute_worktree_id(spec.worktree_root) != self.worktree_id:
            raise ValueError("CROSS_WORKTREE_FORBIDDEN: fixture belongs to different worktree")
        self.fixtures[spec.fixture_id] = spec

    def record_external_side_effect(self, effect_id: str, description: str) -> None:
        """Records an external network/DB mutation that UI reload/restart must NEVER claim to roll back."""
        self.committed_external_side_effects.append({"effect_id": effect_id, "description": description})

    def _bind_cdp_lifecycle_handlers(self, rt: _LiveGtkHostRuntime) -> None:
        def page_reload(params: dict[str, Any], tid: str | None, role: str) -> dict[str, Any]:
            if tid is None:
                return {"__cdp_error__": {"code": -32002, "message": "STALE_TARGET_OR_SESSION: no target"}}
            if role != "controller":
                return {"__cdp_error__": {"code": -32006, "message": "ACTION_OCCLUDED_OR_DISABLED: observer cannot reload"}}
            fixture_id = params.get("fixtureId")
            return self.reload_page(fixture_id=fixture_id)

        rt.server.register_handler("Page.reload", page_reload)

    def boot_fixture(self, build: BuildArtifactSpec, fixture_id: str) -> dict[str, Any]:
        if compute_worktree_id(build.worktree_root) != self.worktree_id:
            return {"status": "rejected_cross_worktree", "active_build_preserved": self.active_runtime is not None}
        if not build.compile_ok or not build.startup_ok:
            raise RuntimeError(f"Initial boot requires valid build: {build.compile_diagnostic or build.startup_diagnostic}")
        fixture = self.fixtures[fixture_id]
        if self.active_runtime is not None:
            self.active_runtime.shutdown()
        rt = _LiveGtkHostRuntime(self.worktree_id, build, fixture, fixture.initial_business_state)
        self._bind_cdp_lifecycle_handlers(rt)
        self.active_runtime = rt
        self.last_known_good_build = build
        return {
            "status": "ok",
            "application_run_id": rt.application_run_id,
            "target_id": rt.target_id,
            "http_url": rt.server.http_url,
            "ws_browser_url": f"ws://127.0.0.1:{rt.server.port}{rt.server.ws_browser_path}",
            "build_identity": build.build_identity,
            "fixture_id": fixture.fixture_id,
            "state_reset": True,
            "external_side_effects_rolled_back": False,
        }

    def reload_page(self, fixture_id: str | None = None) -> dict[str, Any]:
        """Conservative Page.reload: resets in-app state to fixture seed on current build without process restart."""
        assert self.active_runtime is not None, "No active runtime"
        rt = self.active_runtime
        target_fixture = self.fixtures[fixture_id] if fixture_id else rt.fixture
        rt.fixture = target_fixture
        rt.business_state = copy.deepcopy(target_fixture.initial_business_state)
        rt.transient_ime_preedit = ""
        rt.input_adapter.set_scroll(rt.target_id, 0.0, 0.0)
        rt.remount_scene(cancel_gestures=True, preserve_focus_template="")
        return {
            "status": "reloaded_fixture_seed",
            "application_run_id": rt.application_run_id,
            "target_id": rt.target_id,
            "build_identity": rt.build.build_identity,
            "fixture_id": target_fixture.fixture_id,
            "entry_route": target_fixture.entry_route,
            "state_reset": True,
            "transient_ime_preserved": False,
            "handles_invalidated": True,
            "external_side_effects_rolled_back": False,
            "committed_external_effects_count": len(self.committed_external_side_effects),
        }

    def dev_preserve_refresh(
        self,
        candidate: BuildArtifactSpec,
        *,
        allow_explicit_reset: bool = False,
    ) -> dict[str, Any]:
        """Separate dev state-preserving refresh path with strict compile/schema/LKG safety."""
        assert self.active_runtime is not None, "No active runtime"
        rt = self.active_runtime

        if compute_worktree_id(candidate.worktree_root) != self.worktree_id:
            return {
                "status": "rejected_cross_worktree",
                "error_code": "CROSS_WORKTREE_FORBIDDEN",
                "active_build_identity": rt.build.build_identity,
                "active_build_preserved": True,
                "state_reset": False,
                "external_side_effects_rolled_back": False,
            }

        if not candidate.compile_ok:
            return {
                "status": "compile_or_validation_failed",
                "diagnostic": candidate.compile_diagnostic or "build validation failed",
                "active_build_identity": rt.build.build_identity,
                "active_build_preserved": True,
                "state_reset": False,
                "external_side_effects_rolled_back": False,
            }

        compatible = candidate.supports_hot_preserve and (
            candidate.state_schema_version == rt.build.state_schema_version
        )
        if not compatible and not allow_explicit_reset:
            return {
                "status": "restart_or_reset_required",
                "reason": "state_schema_or_hot_update_incompatible",
                "active_build_identity": rt.build.build_identity,
                "candidate_build_identity": candidate.build_identity,
                "active_build_preserved": True,
                "state_reset": False,
                "external_side_effects_rolled_back": False,
            }

        if not candidate.startup_ok:
            return self.clean_restart(candidate, fixture_id=rt.fixture.fixture_id)

        if not compatible and allow_explicit_reset:
            return self.clean_restart(candidate, fixture_id=rt.fixture.fixture_id)

        rt.build = candidate
        rt.transient_ime_preedit = ""
        rt.remount_scene(cancel_gestures=True)
        self.last_known_good_build = candidate
        return {
            "status": "refreshed_state_preserved",
            "application_run_id": rt.application_run_id,
            "target_id": rt.target_id,
            "build_identity": candidate.build_identity,
            "fixture_id": rt.fixture.fixture_id,
            "state_reset": False,
            "transient_ime_preserved": False,
            "handles_invalidated": True,
            "external_side_effects_rolled_back": False,
        }

    def clean_restart(self, candidate: BuildArtifactSpec, *, fixture_id: str | None = None) -> dict[str, Any]:
        """Spawns a fresh run/target/server in the same worktree; falls back to LKG on startup failure."""
        assert self.active_runtime is not None, "No active runtime"
        old_rt = self.active_runtime
        if compute_worktree_id(candidate.worktree_root) != self.worktree_id:
            return {
                "status": "rejected_cross_worktree",
                "error_code": "CROSS_WORKTREE_FORBIDDEN",
                "active_build_identity": old_rt.build.build_identity,
                "active_build_preserved": True,
                "state_reset": False,
                "external_side_effects_rolled_back": False,
            }
        if not candidate.compile_ok:
            return {
                "status": "compile_or_validation_failed",
                "diagnostic": candidate.compile_diagnostic or "compile failed",
                "active_build_identity": old_rt.build.build_identity,
                "active_build_preserved": True,
                "state_reset": False,
                "external_side_effects_rolled_back": False,
            }

        target_fixture = self.fixtures[fixture_id] if fixture_id else old_rt.fixture
        old_run_id = old_rt.application_run_id
        old_target_id = old_rt.target_id
        old_rt.shutdown()
        self.active_runtime = None

        if not candidate.startup_ok:
            assert self.last_known_good_build is not None, "No Last-Known-Good build available"
            lkg = self.last_known_good_build
            new_rt = _LiveGtkHostRuntime(
                self.worktree_id,
                lkg,
                target_fixture,
                target_fixture.initial_business_state,
            )
            self._bind_cdp_lifecycle_handlers(new_rt)
            self.active_runtime = new_rt
            return {
                "status": "recovered_via_last_known_good",
                "failed_build_identity": candidate.build_identity,
                "startup_diagnostic": candidate.startup_diagnostic or "candidate crashed during startup",
                "active_build_identity": lkg.build_identity,
                "fell_back_to_lkg": True,
                "previous_run_id": old_run_id,
                "previous_target_id": old_target_id,
                "application_run_id": new_rt.application_run_id,
                "target_id": new_rt.target_id,
                "http_url": new_rt.server.http_url,
                "fixture_id": target_fixture.fixture_id,
                "state_reset": True,
                "handles_invalidated": True,
                "external_side_effects_rolled_back": False,
                "committed_external_effects_count": len(self.committed_external_side_effects),
            }

        new_rt = _LiveGtkHostRuntime(
            self.worktree_id,
            candidate,
            target_fixture,
            target_fixture.initial_business_state,
        )
        self._bind_cdp_lifecycle_handlers(new_rt)
        self.active_runtime = new_rt
        self.last_known_good_build = candidate
        return {
            "status": "restarted_clean",
            "fell_back_to_lkg": False,
            "previous_run_id": old_run_id,
            "previous_target_id": old_target_id,
            "application_run_id": new_rt.application_run_id,
            "target_id": new_rt.target_id,
            "http_url": new_rt.server.http_url,
            "build_identity": candidate.build_identity,
            "fixture_id": target_fixture.fixture_id,
            "state_reset": True,
            "handles_invalidated": True,
            "external_side_effects_rolled_back": False,
            "committed_external_effects_count": len(self.committed_external_side_effects),
        }

    def close(self) -> None:
        if self.active_runtime is not None:
            self.active_runtime.shutdown()
            self.active_runtime = None

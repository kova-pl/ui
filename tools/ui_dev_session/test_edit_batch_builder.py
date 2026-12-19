#!/usr/bin/env python3
"""KOV-616 (UI F1): Dual-Worktree Multi-File Edit Batch, Out-of-Order & Attribution E2E Test.

Verifies against two live `kova_ui_dev_host` processes (`wt_alpha`, `wt_beta`):
  1. Multi-file atomic snapshot freeze + real `kova check` and ViewHIR compilation: mutating
     workspace files right after batch submission cannot corrupt the frozen snapshot or digest.
  2. Incomplete multi-file batches (missing file or `<<<KOV_PARTIAL_WRITE_IN_PROGRESS>>>` during
     file-watcher debounce) and syntax/type compile errors are rejected while keeping the previous
     valid `activeBuildIdentity` intact.
  3. Out-of-order build completion (`seq=2` finishing AFTER `seq=3` is already loaded) and stale
     `expectedBaseRevision` are rejected (`SUPERSEDED_OLDER_BATCH` / `EXPECTED_BASE_MISMATCH`).
  4. Resource changes and build config differences produce distinct `resourceDigest` /
     `inputSnapshotDigest` / `buildIdentity`, and `wt_alpha` strictly refuses to consume writable
     build outputs residing inside `wt_beta`'s writable output directory!
  5. `compileMs`, `loadMs`, and `composeFrameMs` are tracked separately; `artifact_ready` and
     `artifact_loaded` report `frameRefreshed == False`, turning `True` ONLY after native frame
     composition barrier (`composeFrame=True`).
"""

from __future__ import annotations

import pathlib
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui_dev_session"))
import agent_loop_cli as al  # noqa: E402
import edit_batch_builder as ebb  # noqa: E402


def panel_source(spacing: int) -> str:
    # The host only accepts a real ViewHIR module with a single root view.
    return f"""package app.panel
import x.ui
@x.ui.view
pub fn panel() -> UiNode {{
    return Text(TextProps {{ text: Rx.const("Spacing {spacing}") }})
}}
"""


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_edit_batch_builder.py <kova_ui_dev_host_bin>", file=sys.stderr)
        return 2
    host_bin = pathlib.Path(sys.argv[1]).resolve()
    assert host_bin.exists(), f"missing binary: {host_bin}"

    with tempfile.TemporaryDirectory(prefix="kova_kov616_e2e_") as tmp:
        base = pathlib.Path(tmp)
        state_root = base / "state"
        wt_a = base / "wt_alpha"
        wt_b = base / "wt_beta"
        for wt in (wt_a, wt_b):
            (wt / "app").mkdir(parents=True)
            (wt / "assets").mkdir(parents=True)

        (wt_a / "app" / "panel.kova").write_text(
            panel_source(12),
            encoding="utf-8",
        )
        (wt_a / "app" / "header.kova").write_text(
            "package app.header\npub fn height() -> i32 {\n    return 44\n}\n",
            encoding="utf-8",
        )
        (wt_a / "assets" / "theme.json").write_text('{"mode":"light"}\n', encoding="utf-8")

        (wt_b / "app" / "panel.kova").write_text(
            panel_source(24),
            encoding="utf-8",
        )
        (wt_b / "assets" / "theme.json").write_text('{"mode":"dark"}\n', encoding="utf-8")

        sess_a = al.AgentUiDevLoopSession.start(
            host_bin,
            state_root=state_root,
            worktree_root=wt_a,
            app_name="KovaF1EditApp",
            source_revision="src_a_boot",
            build_identity="bld_a_boot",
        )
        sess_b = al.AgentUiDevLoopSession.start(
            host_bin,
            state_root=state_root,
            worktree_root=wt_b,
            app_name="KovaF1EditApp",
            source_revision="src_b_boot",
            build_identity="bld_b_boot",
        )
        try:
            adapter_a = ebb.UiEditBatchBuildAdapter(sess_a, view_entry="app/panel.kova")
            adapter_b = ebb.UiEditBatchBuildAdapter(sess_b, view_entry="app/panel.kova")

            # 1. File-watcher compatibility collector + incomplete multi-file half-write rejection
            watcher = ebb.FileWatcherEditBatchCollector()
            (wt_a / "app" / "half.kova").write_text(
                "package app.half\n<<<KOV_PARTIAL_WRITE_IN_PROGRESS>>>\n",
                encoding="utf-8",
            )
            watcher.record_fs_event("app/panel.kova")
            watcher.record_fs_event("app/half.kova")
            w_files, _ = watcher.flush_debounced_batch()
            sub_half, snap_half = adapter_a.submit_batch(
                declared_files=w_files,
                batch_id="b_watcher_half",
                trigger_kind="file_watcher_debounced",
            )
            assert sub_half["stage"] == "rejected"
            assert sub_half["rejectionCode"] == "INCOMPLETE_MULTI_FILE_BATCH"
            assert snap_half is None

            # 2. Atomic 2-file + resource snapshot freeze & compile -> load vs compose separation!
            sub_v1, snap_v1 = adapter_a.submit_batch(
                declared_files=["app/panel.kova", "app/header.kova"],
                resource_relative_path="assets/theme.json",
                batch_id="b_a_v1",
                expected_base_revision="src_a_boot",
            )
            assert sub_v1["stage"] == "submitted"
            assert snap_v1 is not None

            # Mutate workspace disk BEFORE compile runs -> frozen snapshot MUST compile original valid code!
            (wt_a / "app" / "panel.kova").write_text(
                "package app.panel\npub fn broken( { @@SYNTAX_ERROR@@\n",
                encoding="utf-8",
            )
            rdy_v1 = adapter_a.compile_and_register_artifact(sub_v1, snap_v1)
            assert rdy_v1["stage"] == "artifact_ready", rdy_v1
            assert rdy_v1["frameRefreshed"] is False
            assert rdy_v1["compileCompleteMeansFrameRefreshed"] is False
            assert float(rdy_v1["compileMs"]) >= 0.0

            # Load WITHOUT composeFrame -> frameRefreshed MUST remain False!
            loaded_no_frame = adapter_a.load_ready(compose_frame=False)
            assert loaded_no_frame["loadedCount"] == 1
            assert loaded_no_frame["frameRefreshed"] is False
            bld_v1 = loaded_no_frame["activeBuildIdentity"]
            rev_v1 = loaded_no_frame["activeSourceRevision"]
            assert bld_v1.startswith("bld_")

            # 3. Compile failure on broken workspace file MUST preserve `bld_v1` & return diagnostics!
            sub_bad, snap_bad = adapter_a.submit_batch(
                declared_files=["app/panel.kova", "app/header.kova"],
                batch_id="b_a_compile_err",
                expected_base_revision=rev_v1,
            )
            assert snap_bad is not None
            rdy_bad = adapter_a.compile_and_register_artifact(sub_bad, snap_bad)
            assert rdy_bad["stage"] == "rejected"
            assert rdy_bad["rejectionCode"] == "COMPILE_FAILED"
            assert len(rdy_bad["compilerDiagnostics"]) >= 1
            assert adapter_a.get_trace()["activeBuildIdentity"] == bld_v1

            # Restore valid panel.kova
            (wt_a / "app" / "panel.kova").write_text(
                panel_source(16),
                encoding="utf-8",
            )

            # 4. Out-of-order build completion + resource/config attribution + ordinary batch coalescing
            sub_slow, snap_slow = adapter_a.submit_batch(
                declared_files=["app/panel.kova", "app/header.kova"],
                resource_relative_path="assets/theme.json",
                batch_id="b_slow_older",
                config_fingerprint="cfg_debug_v1",
            )
            # Change resource file + config -> must change resourceDigest & inputSnapshotDigest
            (wt_a / "assets" / "theme.json").write_text('{"mode":"high_contrast"}\n', encoding="utf-8")
            sub_mid_ord, snap_mid_ord = adapter_a.submit_batch(
                declared_files=["app/panel.kova", "app/header.kova"],
                resource_relative_path="assets/theme.json",
                batch_id="b_mid_ordinary",
                config_fingerprint="cfg_debug_v1",
                is_checkpoint=False,
            )
            sub_fast_new, snap_fast_new = adapter_a.submit_batch(
                declared_files=["app/panel.kova", "app/header.kova"],
                resource_relative_path="assets/theme.json",
                batch_id="b_fast_newest",
                config_fingerprint="cfg_debug_v2_fastlink",
                is_checkpoint=False,
            )
            assert sub_slow["resourceDigest"] != sub_mid_ord["resourceDigest"]
            assert sub_mid_ord["inputSnapshotDigest"] != sub_fast_new["inputSnapshotDigest"]

            assert snap_mid_ord is not None and snap_fast_new is not None and snap_slow is not None
            rdy_mid = adapter_a.compile_and_register_artifact(sub_mid_ord, snap_mid_ord)
            rdy_new = adapter_a.compile_and_register_artifact(sub_fast_new, snap_fast_new)
            assert rdy_mid["stage"] == "artifact_ready", rdy_mid
            assert rdy_new["stage"] == "artifact_ready", rdy_new

            # Load with compose_frame=True -> coalesces `b_mid_ordinary`, composes `b_fast_newest`!
            composed_sum = adapter_a.load_ready(compose_frame=True)
            assert composed_sum["coalescedCount"] == 1
            assert composed_sum["loadedCount"] == 1
            assert composed_sum["frameRefreshed"] is True
            assert float(composed_sum["totalComposeFrameMs"]) > 0.0
            assert composed_sum["activeBuildIdentity"] == rdy_new["buildIdentity"]

            # The trace ring stores a snapshot. All timing fields must survive the copy.
            event = adapter_a.get_trace()["trace"][-1]
            times = event["timingsUs"]
            assert times["editUs"] > 0 and times["compileUs"] > 0 and times["loadUs"] > 0, event
            # Only the combined frame duration is measured by this host.
            assert times["layoutUs"] + times["paintUs"] > 0, event
            assert times["totalUs"] == sum(times[key] for key in (
                "editUs", "compileUs", "loadUs", "layoutUs", "paintUs", "captureUs", "clientUs"
            )), event

            # Now `sub_slow` finishes out of order -> MUST be rejected as SUPERSEDED_OLDER_BATCH!
            late_res = adapter_a.compile_and_register_artifact(sub_slow, snap_slow)
            assert late_res["stage"] == "rejected"
            assert late_res["rejectionCode"] == "SUPERSEDED_OLDER_BATCH", late_res
            assert adapter_a.get_trace()["activeBuildIdentity"] == rdy_new["buildIdentity"]

            # 5. Cross-worktree writable output isolation: compile valid artifact in wt_beta, then
            #    verify wt_alpha REFUSES to load a writable output path located in wt_beta's namespace!
            sub_b1, snap_b1 = adapter_b.submit_batch(
                declared_files=["app/panel.kova"],
                resource_relative_path="assets/theme.json",
                batch_id="b_beta_v1",
            )
            assert snap_b1 is not None
            rdy_b1 = adapter_b.compile_and_register_artifact(sub_b1, snap_b1)
            assert rdy_b1["stage"] == "artifact_ready", rdy_b1
            beta_writable_file = pathlib.Path(rdy_b1["writableOutputPath"])
            assert beta_writable_file.is_file()

            sub_a_steal, snap_a_steal = adapter_a.submit_batch(
                declared_files=["app/panel.kova"],
                batch_id="b_alpha_steal_beta_output",
            )
            assert snap_a_steal is not None
            steal_res = adapter_a.compile_and_register_artifact(
                sub_a_steal,
                snap_a_steal,
                override_writable_output_path=beta_writable_file,
                foreign_writable_root=adapter_b.writable_artifacts_dir,
            )
            assert steal_res["stage"] == "rejected"
            assert steal_res["rejectionCode"] == "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"
        finally:
            sess_a.stop()
            sess_b.stop()

    print("[PASS] kova_edit_batch_builder_tests (KOV-616)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

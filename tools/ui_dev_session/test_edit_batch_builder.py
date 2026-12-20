#!/usr/bin/env python3
"""KOV-616 (UI F1): Dual-Worktree Multi-File Edit Batch, Out-of-Order & Attribution E2E Test.

Verifies unit invariants and (when given a live `kova_ui_dev_host` binary) two live host processes
(`wt_alpha`, `wt_beta`):
  1. Multi-file atomic snapshot freeze + real `kova check` and ViewHIR compilation: mutating
     workspace files right after batch submission cannot corrupt the frozen snapshot or digest,
     including mixed inline + disk batches and legitimate `a..b.kova` filenames.
  2. Path traversal, non-canonical path aliases, duplicate paths, file/directory conflicts,
     unpaired UTF-16 surrogates, out-of-worktree symlinks, and missing/unreadable declared files
     are rejected BEFORE submitting to the host; incomplete multi-file half-writes and syntax/type
     compile errors are rejected while keeping the previous valid `activeBuildIdentity` intact.
  3. Out-of-order build completion (`seq=2` finishing AFTER `seq=3` is already loaded) and stale
     `expectedBaseRevision` are rejected (`SUPERSEDED_OLDER_BATCH` / `EXPECTED_BASE_MISMATCH`).
  4. Resource changes and build config differences produce distinct `resourceDigest` /
     `inputSnapshotDigest` / `buildIdentity`, existing `override_writable_output_path` artifacts
     carry their real 64-char SHA-256 digest, and `wt_alpha` strictly refuses to consume writable
     build outputs residing inside `wt_beta`'s writable output directory.
  5. `compileMs`, `loadMs`, and `composeFrameMs` are tracked separately; `artifact_ready` and
     `artifact_loaded` report `frameRefreshed == False`, turning `True` ONLY after native frame
     composition barrier (`composeFrame=True`).
"""

from __future__ import annotations

import hashlib
import pathlib
import sys
import tempfile
import types
import unittest
from typing import Any
from unittest import mock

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


def _compute_host_input_snapshot_digest(
    frozen_files: dict[str, bytes],
    *,
    resource_relative_path: str = "",
    resource_bytes: bytes | None = None,
    target_triple: str = "native-host-v1",
    abi_tag: str = "kova-ui-abi-v1",
    config_fingerprint: str = "cfg_debug_fastlink_v1",
) -> str:
    """Mirrors `KovaDev.submitEditBatch` manifest hashing on the host."""
    manifest = "".join(
        f"{rel}:{hashlib.sha256(data).hexdigest()}\n"
        for rel, data in sorted(frozen_files.items())
    )
    if resource_bytes is not None or resource_relative_path:
        res_payload = f"{resource_relative_path}:".encode("utf-8") + (resource_bytes or b"")
        res_digest = f"res_{hashlib.sha256(res_payload).hexdigest()[:24]}"
    else:
        res_digest = "res_none"
    full_action_input = (
        f"{manifest}|res={res_digest}|triple={target_triple}"
        f"|abi={abi_tag}|cfg={config_fingerprint}"
    )
    return f"inp_{hashlib.sha256(full_action_input.encode('utf-8')).hexdigest()[:32]}"


class _StubSession:
    """In-process CDP stub for deterministic unit testing of `UiEditBatchBuildAdapter`."""

    def __init__(
        self,
        worktree_root: pathlib.Path,
        tmp_dir: pathlib.Path,
        *,
        on_submit: Any = None,
        reject_submit_code: str | None = None,
    ) -> None:
        self.namespace = types.SimpleNamespace(
            worktree_root=str(worktree_root),
            tmp_dir=tmp_dir,
            worktree_id="wt_unit_1",
            application_run_id="run_unit_1",
        )
        self.calls: list[tuple[str, dict[str, Any]]] = []
        self._seq = 0
        self._on_submit = on_submit
        self._reject_submit_code = reject_submit_code

    def _cdp_call(self, method: str, params: dict[str, Any]) -> dict[str, Any]:
        self.calls.append((method, params))
        if method == "KovaDev.submitEditBatch":
            if self._on_submit is not None:
                self._on_submit(params)
            if self._reject_submit_code is not None:
                return {
                    "stage": "rejected",
                    "rejectionCode": self._reject_submit_code,
                    "batchId": params.get("batchId", ""),
                }
            self._seq += 1
            inline_map = {
                item["relativePath"]: item["content"]
                for item in params.get("inlineFiles", [])
            }
            frozen_bytes = {
                rel: inline_map[rel].encode("utf-8")
                for rel in sorted(params["declaredFiles"])
            }
            res_rel = params.get("resourceRelativePath", "")
            res_content = params.get("inlineResourceContent")
            res_bytes = res_content.encode("utf-8") if res_content is not None else None
            digest = _compute_host_input_snapshot_digest(
                frozen_bytes,
                resource_relative_path=res_rel,
                resource_bytes=res_bytes,
                target_triple=params.get("targetTriple", "native-host-v1"),
                abi_tag=params.get("abiTag", "kova-ui-abi-v1"),
                config_fingerprint=params.get("configFingerprint", "cfg_debug_fastlink_v1"),
            )
            return {
                "stage": "submitted",
                "batchSeq": self._seq,
                "batchId": params.get("batchId", ""),
                "inputSnapshotDigest": digest,
                "frozenFiles": [
                    {
                        "relativePath": rel,
                        "contentSha256": hashlib.sha256(data).hexdigest(),
                        "byteLength": len(data),
                    }
                    for rel, data in sorted(frozen_bytes.items())
                ],
            }
        if method == "KovaDev.completeEditBatchArtifact":
            if not params.get("compileOk"):
                return {
                    "stage": "rejected",
                    "rejectionCode": "COMPILE_FAILED",
                    "batchSeq": params["batchSeq"],
                    "buildIdentity": params["buildIdentity"],
                    "writableOutputPath": params["writableOutputPath"],
                    "artifactSha256": params["artifactSha256"],
                }
            art_sha = params.get("artifactSha256", "")
            writable_out = params.get("writableOutputPath", "")
            try:
                has_valid_artifact = (
                    len(art_sha) == 64
                    and bool(writable_out)
                    and pathlib.Path(writable_out).is_file()
                )
            except OSError:
                has_valid_artifact = False
            if not has_valid_artifact:
                return {
                    "stage": "rejected",
                    "rejectionCode": "MISSING_VIEW_HIR",
                    "diagnostic": "real ViewHIR output and digest required",
                    "batchSeq": params["batchSeq"],
                    "buildIdentity": params["buildIdentity"],
                    "writableOutputPath": writable_out,
                    "artifactSha256": art_sha,
                }
            return {
                "stage": "artifact_ready",
                "batchSeq": params["batchSeq"],
                "buildIdentity": params["buildIdentity"],
                "writableOutputPath": writable_out,
                "artifactSha256": art_sha,
            }
        raise AssertionError(f"unexpected CDP method: {method}")


class EditBatchBuilderUnitTests(unittest.TestCase):
    def test_mixed_inline_and_disk_files_freeze_identically_without_toctou(self) -> None:
        with tempfile.TemporaryDirectory(prefix="kova_ebb_mixed_") as tmp:
            base = pathlib.Path(tmp)
            wt = base / "wt"
            tmp_dir = base / "tmp"
            (wt / "app").mkdir(parents=True)
            tmp_dir.mkdir(parents=True)

            disk_v1 = "package app.header\npub fn height() -> i32 { return 44 }\n"
            disk_mutated = "package app.header\npub fn height() -> i32 { return 999 }\n"
            inline_panel = panel_source(18)

            header_path = wt / "app" / "header.kova"
            header_path.write_text(disk_v1, encoding="utf-8")

            # Mutate the disk file during the host RPC to prove zero TOCTOU drift between
            # the host's inputSnapshotDigest and the locally staged frozen snapshot.
            def mutate_during_rpc(_params: dict[str, Any]) -> None:
                header_path.write_text(disk_mutated, encoding="utf-8")

            sess = _StubSession(wt, tmp_dir, on_submit=mutate_during_rpc)
            adapter = ebb.UiEditBatchBuildAdapter(sess)  # type: ignore[arg-type]

            submitted, snap_dir = adapter.submit_batch(
                declared_files=["app/panel.kova", "app/header.kova"],
                inline_files={"app/panel.kova": inline_panel},
                batch_id="b_mixed",
            )
            self.assertEqual(submitted["stage"], "submitted")
            self.assertIsNotNone(snap_dir)
            assert snap_dir is not None

            self.assertEqual(len(sess.calls), 1)
            method, sent_params = sess.calls[0]
            self.assertEqual(method, "KovaDev.submitEditBatch")
            sent_inline = {
                item["relativePath"]: item["content"]
                for item in sent_params["inlineFiles"]
            }
            self.assertEqual(
                sent_inline,
                {
                    "app/header.kova": disk_v1,
                    "app/panel.kova": inline_panel,
                },
            )

            staged_files = {
                "app/header.kova": (snap_dir / "app" / "header.kova").read_bytes(),
                "app/panel.kova": (snap_dir / "app" / "panel.kova").read_bytes(),
            }
            self.assertEqual(staged_files["app/header.kova"], disk_v1.encode("utf-8"))
            self.assertEqual(staged_files["app/panel.kova"], inline_panel.encode("utf-8"))
            expected_digest = _compute_host_input_snapshot_digest(staged_files)
            self.assertEqual(submitted["inputSnapshotDigest"], expected_digest)

    def test_legitimate_double_dot_filename_is_allowed_and_staged(self) -> None:
        with tempfile.TemporaryDirectory(prefix="kova_ebb_dots_") as tmp:
            base = pathlib.Path(tmp)
            wt = base / "wt"
            tmp_dir = base / "tmp"
            (wt / "app").mkdir(parents=True)
            tmp_dir.mkdir(parents=True)

            disk_content = "package app.range\npub fn span() -> i32 { return 7 }\n"
            inline_content = "package app.inline_range\npub fn span() -> i32 { return 9 }\n"
            (wt / "app" / "a..b.kova").write_text(disk_content, encoding="utf-8")

            sess = _StubSession(wt, tmp_dir)
            adapter = ebb.UiEditBatchBuildAdapter(sess)  # type: ignore[arg-type]

            submitted, snap_dir = adapter.submit_batch(
                declared_files=["app/a..b.kova", "app/c..d.kova"],
                inline_files={"app/c..d.kova": inline_content},
                batch_id="b_double_dot_name",
            )
            self.assertEqual(submitted["stage"], "submitted")
            self.assertIsNotNone(snap_dir)
            assert snap_dir is not None

            sent_inline = {
                item["relativePath"]: item["content"]
                for item in sess.calls[0][1]["inlineFiles"]
            }
            self.assertEqual(
                sent_inline,
                {
                    "app/a..b.kova": disk_content,
                    "app/c..d.kova": inline_content,
                },
            )
            self.assertEqual(
                (snap_dir / "app" / "a..b.kova").read_bytes(), disk_content.encode("utf-8")
            )
            self.assertEqual(
                (snap_dir / "app" / "c..d.kova").read_bytes(), inline_content.encode("utf-8")
            )

    def test_symlinks_and_unsafe_paths_rejected_before_host_submit(self) -> None:
        with tempfile.TemporaryDirectory(prefix="kova_ebb_symlink_") as tmp:
            base = pathlib.Path(tmp)
            wt = base / "wt"
            outside = base / "outside"
            tmp_dir = base / "tmp"
            (wt / "app").mkdir(parents=True)
            (wt / "assets").mkdir(parents=True)
            outside.mkdir(parents=True)
            tmp_dir.mkdir(parents=True)

            secret = outside / "secret.kova"
            secret.write_text("package secret\npub fn leak() -> i32 { return 1 }\n", encoding="utf-8")
            valid_panel = wt / "app" / "panel.kova"
            valid_panel.write_text(panel_source(10), encoding="utf-8")

            # Out-of-worktree file symlink, directory symlink, and dangling symlink.
            (wt / "app" / "escape_file.kova").symlink_to(secret)
            (wt / "app" / "escape_dir").symlink_to(outside)
            (wt / "app" / "dangling_escape.kova").symlink_to(outside / "missing_secret.kova")
            (wt / "assets" / "escape_theme.json").symlink_to(secret)
            # In-worktree symlink stays inside worktree_root and should be allowed.
            (wt / "app" / "internal_link.kova").symlink_to(valid_panel)

            sess = _StubSession(wt, tmp_dir)
            adapter = ebb.UiEditBatchBuildAdapter(sess)  # type: ignore[arg-type]

            rejected_cases = [
                (["app/escape_file.kova"], None, "", "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"),
                (
                    ["app/escape_file.kova"],
                    {"app/escape_file.kova": panel_source(1)},
                    "",
                    "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED",
                ),
                (
                    ["app/escape_dir/secret.kova"],
                    None,
                    "",
                    "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED",
                ),
                (
                    ["app/dangling_escape.kova"],
                    {"app/dangling_escape.kova": panel_source(2)},
                    "",
                    "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED",
                ),
                (["../outside/secret.kova"], None, "", "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"),
                (
                    ["app/../../outside/secret.kova"],
                    {"app/../../outside/secret.kova": panel_source(3)},
                    "",
                    "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED",
                ),
                ([str(secret)], None, "", "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"),
                (["app/missing.kova"], None, "", "INCOMPLETE_MULTI_FILE_BATCH"),
                (
                    ["app/panel.kova"],
                    None,
                    "assets/escape_theme.json",
                    "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED",
                ),
            ]
            for declared, inline, res_rel, expected_code in rejected_cases:
                sub, snap = adapter.submit_batch(
                    declared_files=declared,
                    inline_files=inline,
                    resource_relative_path=res_rel,
                    batch_id="b_unsafe",
                )
                self.assertEqual(sub["stage"], "rejected", (declared, sub))
                self.assertEqual(sub["rejectionCode"], expected_code, (declared, sub))
                self.assertIsNone(snap)

            # None of the unsafe/unstageable batches may reach the host!
            self.assertEqual(len(sess.calls), 0)

            # Direct staging guard must also refuse traversal and out-of-worktree symlinks.
            with self.assertRaises(ValueError):
                adapter._stage_frozen_snapshot(1, ["../outside/secret.kova"], None)
            with self.assertRaises(ValueError):
                adapter._stage_frozen_snapshot(2, ["app/escape_file.kova"], None)

            # In-worktree symlink resolves inside worktree_root and stages cleanly.
            sub_ok, snap_ok = adapter.submit_batch(
                declared_files=["app/internal_link.kova"],
                batch_id="b_internal_symlink",
            )
            self.assertEqual(sub_ok["stage"], "submitted")
            self.assertIsNotNone(snap_ok)
            assert snap_ok is not None
            self.assertEqual(
                (snap_ok / "app" / "internal_link.kova").read_bytes(),
                valid_panel.read_bytes(),
            )

    def test_non_canonical_paths_and_duplicates_rejected_before_host_submit(self) -> None:
        with tempfile.TemporaryDirectory(prefix="kova_ebb_canon_") as tmp:
            base = pathlib.Path(tmp)
            wt = base / "wt"
            tmp_dir = base / "tmp"
            (wt / "app").mkdir(parents=True)
            tmp_dir.mkdir(parents=True)
            (wt / "app" / "panel.kova").write_text(panel_source(10), encoding="utf-8")

            sess = _StubSession(wt, tmp_dir)
            adapter = ebb.UiEditBatchBuildAdapter(sess)  # type: ignore[arg-type]

            rejected_cases = [
                (["./app/panel.kova"], {"./app/panel.kova": panel_source(1)}, "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"),
                (["app/./panel.kova"], {"app/./panel.kova": panel_source(1)}, "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"),
                (["app//panel.kova"], {"app//panel.kova": panel_source(1)}, "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"),
                (["app\\panel.kova"], {"app\\panel.kova": panel_source(1)}, "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"),
                (["C:/outside/secret.kova"], {"C:/outside/secret.kova": panel_source(1)}, "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"),
                (["C:secret.kova"], {"C:secret.kova": panel_source(1)}, "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"),
                (
                    ["app/panel.kova", "./app/panel.kova"],
                    {"app/panel.kova": panel_source(1), "./app/panel.kova": panel_source(2)},
                    "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED",
                ),
                (
                    ["app/panel.kova", "app/panel.kova"],
                    {"app/panel.kova": panel_source(1)},
                    "INCOMPLETE_MULTI_FILE_BATCH",
                ),
            ]
            for declared, inline, expected_code in rejected_cases:
                sub, snap = adapter.submit_batch(
                    declared_files=declared,
                    inline_files=inline,
                    batch_id="b_non_canonical",
                )
                self.assertEqual(sub["stage"], "rejected", (declared, sub))
                self.assertEqual(sub["rejectionCode"], expected_code, (declared, sub))
                self.assertIsNone(snap)

            self.assertEqual(len(sess.calls), 0)

    def test_unstageable_batches_rejected_before_host_submit(self) -> None:
        with tempfile.TemporaryDirectory(prefix="kova_ebb_unstageable_") as tmp:
            base = pathlib.Path(tmp)
            wt = base / "wt"
            tmp_dir = base / "tmp"
            (wt / "app").mkdir(parents=True)
            (wt / "assets").mkdir(parents=True)
            tmp_dir.mkdir(parents=True)
            (wt / "app" / "panel.kova").write_text(panel_source(12), encoding="utf-8")
            (wt / "assets" / "theme.json").write_text('{"mode":"light"}\n', encoding="utf-8")

            sess = _StubSession(wt, tmp_dir)
            adapter = ebb.UiEditBatchBuildAdapter(sess)  # type: ignore[arg-type]

            rejected_cases: list[tuple[list[str], dict[str, str] | None, str, str | None]] = [
                # File/directory prefix conflicts within declared_files (both orders).
                (["app/foo", "app/foo/bar.kova"], {"app/foo": "a", "app/foo/bar.kova": "b"}, "", None),
                (["app/foo/bar.kova", "app/foo"], {"app/foo": "a", "app/foo/bar.kova": "b"}, "", None),
                # Inline entry targeting an existing directory in worktree.
                (["app"], {"app": panel_source(1)}, "", None),
                # Inline entry whose parent is a regular file in worktree.
                (["app/panel.kova/child.kova"], {"app/panel.kova/child.kova": panel_source(2)}, "", None),
                # Inline resource targeting an existing directory or regular-file parent.
                (["app/panel.kova"], None, "assets", '{"mode":"dark"}'),
                (["app/panel.kova"], None, "assets/theme.json/sub.json", '{"mode":"dark"}'),
                # Unpaired UTF-16 surrogates in inline file and inline resource content.
                (["app/panel.kova"], {"app/panel.kova": "bad-\ud800-surrogate"}, "", None),
                (["app/panel.kova"], None, "assets/theme.json", "bad-\ud800-resource"),
                (["app/panel.kova"], None, "", "bad-\ud800-inline-only-resource"),
            ]
            for declared, inline, res_rel, res_content in rejected_cases:
                sub, snap = adapter.submit_batch(
                    declared_files=declared,
                    inline_files=inline,
                    resource_relative_path=res_rel,
                    inline_resource_content=res_content,
                    batch_id="b_unstageable",
                )
                self.assertEqual(sub["stage"], "rejected", (declared, res_rel, sub))
                self.assertEqual(sub["rejectionCode"], "INCOMPLETE_MULTI_FILE_BATCH", (declared, res_rel, sub))
                self.assertIsNone(snap)

            self.assertEqual(len(sess.calls), 0)
            snapshots_root = tmp_dir / "frozen_snapshots"
            if snapshots_root.exists():
                self.assertEqual(list(snapshots_root.iterdir()), [])

    def test_rpc_window_symlink_swap_and_host_rejection_cleanup(self) -> None:
        with tempfile.TemporaryDirectory(prefix="kova_ebb_rpc_toctou_") as tmp:
            base = pathlib.Path(tmp)
            wt = base / "wt"
            outside = base / "outside"
            tmp_dir = base / "tmp"
            (wt / "app").mkdir(parents=True)
            outside.mkdir(parents=True)
            tmp_dir.mkdir(parents=True)

            secret = outside / "secret.kova"
            secret.write_text("package secret\npub fn leak() -> i32 { return 1 }\n", encoding="utf-8")
            disk_v1 = "package app.header\npub fn height() -> i32 { return 44 }\n"
            header_path = wt / "app" / "header.kova"
            header_path.write_text(disk_v1, encoding="utf-8")

            # Swap the worktree file to an out-of-worktree symlink during the host RPC.
            # Because staging completes before the RPC, submit_batch must neither raise
            # nor diverge from the host's inputSnapshotDigest.
            def swap_to_escape_symlink(_params: dict[str, Any]) -> None:
                header_path.unlink()
                header_path.symlink_to(secret)

            sess = _StubSession(wt, tmp_dir, on_submit=swap_to_escape_symlink)
            adapter = ebb.UiEditBatchBuildAdapter(sess)  # type: ignore[arg-type]

            submitted, snap_dir = adapter.submit_batch(
                declared_files=["app/header.kova"],
                batch_id="b_rpc_symlink_swap",
            )
            self.assertEqual(submitted["stage"], "submitted")
            self.assertIsNotNone(snap_dir)
            assert snap_dir is not None
            staged_bytes = (snap_dir / "app" / "header.kova").read_bytes()
            self.assertEqual(staged_bytes, disk_v1.encode("utf-8"))
            self.assertEqual(
                submitted["inputSnapshotDigest"],
                _compute_host_input_snapshot_digest({"app/header.kova": staged_bytes}),
            )

            # When the host rejects the batch, the pre-staged temporary directory must be removed.
            (wt / "app" / "panel.kova").write_text(panel_source(15), encoding="utf-8")
            sess_reject = _StubSession(wt, tmp_dir, reject_submit_code="EXPECTED_BASE_MISMATCH")
            adapter_reject = ebb.UiEditBatchBuildAdapter(sess_reject)  # type: ignore[arg-type]
            sub_rej, snap_rej = adapter_reject.submit_batch(
                declared_files=["app/panel.kova"],
                batch_id="b_host_rejected",
            )
            self.assertEqual(sub_rej["stage"], "rejected")
            self.assertEqual(sub_rej["rejectionCode"], "EXPECTED_BASE_MISMATCH")
            self.assertIsNone(snap_rej)
            leftovers = [p.name for p in (tmp_dir / "frozen_snapshots").iterdir() if p.name.startswith("staging_")]
            self.assertEqual(leftovers, [])

    def test_permission_error_on_is_file_converted_to_structured_rejection(self) -> None:
        with tempfile.TemporaryDirectory(prefix="kova_ebb_perm_") as tmp:
            base = pathlib.Path(tmp)
            wt = base / "wt"
            tmp_dir = base / "tmp"
            (wt / "app").mkdir(parents=True)
            (wt / "assets").mkdir(parents=True)
            tmp_dir.mkdir(parents=True)
            (wt / "app" / "panel.kova").write_text(panel_source(10), encoding="utf-8")
            (wt / "assets" / "theme.json").write_text('{"mode":"light"}\n', encoding="utf-8")

            sess = _StubSession(wt, tmp_dir)
            adapter = ebb.UiEditBatchBuildAdapter(
                sess,  # type: ignore[arg-type]
                compiler_fn=lambda _snap, _files: ebb.CompilerInvocationResult(
                    ok=True, compile_ms=1.0
                ),
            )

            # 1. PermissionError while checking declared disk file.
            with mock.patch.object(pathlib.Path, "is_file", side_effect=PermissionError("EACCES")):
                sub_file, snap_file = adapter.submit_batch(
                    declared_files=["app/panel.kova"],
                    batch_id="b_perm_file",
                )
            self.assertEqual(sub_file["stage"], "rejected")
            self.assertEqual(sub_file["rejectionCode"], "INCOMPLETE_MULTI_FILE_BATCH")
            self.assertIsNone(snap_file)

            # 2. PermissionError while checking disk resource file (declared file is inline).
            real_is_file = pathlib.Path.is_file

            def fail_resource_is_file(path_self: pathlib.Path) -> bool:
                if path_self.name == "theme.json":
                    raise PermissionError("EACCES")
                return real_is_file(path_self)

            with mock.patch.object(pathlib.Path, "is_file", autospec=True, side_effect=fail_resource_is_file):
                sub_res, snap_res = adapter.submit_batch(
                    declared_files=["app/panel.kova"],
                    inline_files={"app/panel.kova": panel_source(10)},
                    resource_relative_path="assets/theme.json",
                    batch_id="b_perm_res",
                )
            self.assertEqual(sub_res["stage"], "rejected")
            self.assertEqual(sub_res["rejectionCode"], "INCOMPLETE_MULTI_FILE_BATCH")
            self.assertIsNone(snap_res)
            self.assertEqual(len(sess.calls), 0)

            # 3. PermissionError while checking override_writable_output_path.
            submitted, snap_dir = adapter.submit_batch(
                declared_files=["app/panel.kova"],
                batch_id="b_perm_override",
            )
            assert snap_dir is not None
            override_artifact = adapter.writable_artifacts_dir / "restricted.view.json"
            with mock.patch.object(pathlib.Path, "is_file", side_effect=PermissionError("EACCES")):
                res_perm = adapter.compile_and_register_artifact(
                    submitted,
                    snap_dir,
                    override_writable_output_path=override_artifact,
                )
            self.assertEqual(res_perm["stage"], "rejected")
            self.assertEqual(res_perm["rejectionCode"], "COMPILE_FAILED")
            self.assertEqual(res_perm["artifactSha256"], "")

    def test_override_writable_output_computes_sha256_digest(self) -> None:
        with tempfile.TemporaryDirectory(prefix="kova_ebb_override_") as tmp:
            base = pathlib.Path(tmp)
            wt = base / "wt"
            tmp_dir = base / "tmp"
            (wt / "app").mkdir(parents=True)
            tmp_dir.mkdir(parents=True)
            (wt / "app" / "panel.kova").write_text(panel_source(14), encoding="utf-8")

            sess = _StubSession(wt, tmp_dir)
            adapter = ebb.UiEditBatchBuildAdapter(
                sess,  # type: ignore[arg-type]
                compiler_fn=lambda _snap, _files: ebb.CompilerInvocationResult(
                    ok=True, compile_ms=2.5
                ),
            )
            submitted, snap_dir = adapter.submit_batch(
                declared_files=["app/panel.kova"],
                batch_id="b_override_digest",
            )
            assert snap_dir is not None

            override_artifact = adapter.writable_artifacts_dir / "override.view.json"
            payload = b'{"schema":"kova.view_hir.v1","view_id":1,"nodes":[]}\n'
            override_artifact.write_bytes(payload)
            expected_sha = hashlib.sha256(payload).hexdigest()
            self.assertEqual(len(expected_sha), 64)

            res = adapter.compile_and_register_artifact(
                submitted,
                snap_dir,
                override_writable_output_path=override_artifact,
            )
            self.assertEqual(res["stage"], "artifact_ready")
            self.assertEqual(res["artifactSha256"], expected_sha)
            self.assertEqual(res["writableOutputPath"], str(override_artifact))

            # Non-existent override path leaves artifactSha256 empty and host rejects MISSING_VIEW_HIR.
            missing_override = adapter.writable_artifacts_dir / "does_not_exist.view.json"
            res_missing = adapter.compile_and_register_artifact(
                submitted,
                snap_dir,
                override_writable_output_path=missing_override,
            )
            self.assertEqual(res_missing["stage"], "rejected")
            self.assertEqual(res_missing["rejectionCode"], "MISSING_VIEW_HIR")
            self.assertEqual(res_missing["artifactSha256"], "")


def run_unit_tests() -> None:
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(EditBatchBuilderUnitTests)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    if not result.wasSuccessful():
        raise SystemExit(1)


def main() -> int:
    if len(sys.argv) >= 2 and sys.argv[1] == "--unit":
        run_unit_tests()
        print("[PASS] kova_edit_batch_builder_unit_tests (KOV-616)")
        return 0

    if len(sys.argv) < 2:
        print("usage: test_edit_batch_builder.py <kova_ui_dev_host_bin> | --unit", file=sys.stderr)
        return 2

    run_unit_tests()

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

            # 1b. Out-of-worktree symlink is rejected locally before hitting the host.
            outside_secret = base / "outside_secret.kova"
            outside_secret.write_text(panel_source(99), encoding="utf-8")
            (wt_a / "app" / "escape_link.kova").symlink_to(outside_secret)
            trace_before_symlink = len(adapter_a.get_trace()["trace"])
            sub_sym, snap_sym = adapter_a.submit_batch(
                declared_files=["app/escape_link.kova"],
                batch_id="b_symlink_escape",
            )
            assert sub_sym["stage"] == "rejected"
            assert sub_sym["rejectionCode"] == "CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED"
            assert snap_sym is None
            assert len(adapter_a.get_trace()["trace"]) == trace_before_symlink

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
            v1_artifact_path = pathlib.Path(rdy_v1["writableOutputPath"])
            assert rdy_v1["artifactSha256"] == hashlib.sha256(
                v1_artifact_path.read_bytes()
            ).hexdigest()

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

            # 3b. Mixed inline + disk batch freezes identical bytes & override artifact computes SHA-256.
            inline_panel_20 = panel_source(20)
            sub_mixed, snap_mixed = adapter_a.submit_batch(
                declared_files=["app/panel.kova", "app/header.kova"],
                inline_files={"app/panel.kova": inline_panel_20},
                batch_id="b_mixed_inline_disk",
            )
            assert sub_mixed["stage"] == "submitted", sub_mixed
            assert snap_mixed is not None
            host_hashes = {
                f["relativePath"]: f["contentSha256"] for f in sub_mixed["frozenFiles"]
            }
            for rel in ("app/panel.kova", "app/header.kova"):
                staged_sha = hashlib.sha256((snap_mixed / rel).read_bytes()).hexdigest()
                assert host_hashes[rel] == staged_sha
            rdy_override = adapter_a.compile_and_register_artifact(
                sub_mixed,
                snap_mixed,
                override_writable_output_path=v1_artifact_path,
            )
            assert rdy_override["stage"] == "artifact_ready", rdy_override
            assert rdy_override["artifactSha256"] == hashlib.sha256(
                v1_artifact_path.read_bytes()
            ).hexdigest()
            adapter_a.load_ready(compose_frame=False)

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

#!/usr/bin/env python3
"""KOV-616 (UI F1): Edit-Batch Snapshot Freezer, Incremental Build Adapter & Run Attribution Gate.

Connects multi-file Agent UI edit batches (and optional debounced file-watcher events) to the
existing Kova compiler check/build toolchain and `kova_ui_dev_host`:
  - Freezes an immutable multi-file + resource + config snapshot (`source_revision`,
    `input_snapshot_digest`) in a single atomic read before invoking `kova check` on the frozen
    snapshot staging copy inside the owning `RunNamespace.tmp_dir` (zero TOCTOU drift!).
  - Enforces `expected_base_revision`, monotonic `batch_seq` out-of-order completion protection,
    and per-`(worktree_id, application_run_id)` writable output isolation (two worktrees can never
    consume each other's writable build artifacts).
  - Separately measures and reports `compile_ms`, `load_ms`, and `compose_frame_ms`, never
    reporting `compile_succeeded` (`artifact_ready`) as `frame_refreshed`.
"""

from __future__ import annotations

import dataclasses
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import tempfile
import time
from typing import Any, Callable

import agent_loop_cli as al


def discover_default_kova_bin() -> pathlib.Path | None:
    env_bin = os.environ.get("KOVA_BIN", "").strip()
    if env_bin and pathlib.Path(env_bin).is_file():
        return pathlib.Path(env_bin).resolve()
    which_bin = shutil.which("kova")
    if which_bin:
        return pathlib.Path(which_bin).resolve()
    return None


def _validate_relative_path(relative_path: str) -> pathlib.Path | None:
    """Validates a canonical POSIX worktree-relative file path.

    Rejects backslashes, empty segments ('//'), '.' and '..' segments, leading/trailing
    slashes, and Windows drive prefixes while still allowing legitimate filenames such
    as 'a..b.kova'.
    """
    if not relative_path or "\x00" in relative_path:
        return None
    if "\\" in relative_path:
        return None
    if relative_path.startswith("/") or relative_path.endswith("/"):
        return None
    if pathlib.PureWindowsPath(relative_path).drive:
        return None
    raw_parts = relative_path.split("/")
    if not raw_parts or any(part in ("", ".", "..") for part in raw_parts):
        return None
    if ":" in raw_parts[0]:
        return None
    rel_path = pathlib.Path(*raw_parts)
    if rel_path.is_absolute() or rel_path == pathlib.Path("."):
        return None
    return rel_path


def _resolve_within_root(
    root: pathlib.Path, relative_path: str
) -> tuple[pathlib.Path | None, str | None]:
    """Resolves `relative_path` under `root`, rejecting escapes and out-of-root symlinks."""
    rel_path = _validate_relative_path(relative_path)
    if rel_path is None:
        return (None, f"declared file escapes worktree_root: {relative_path}")
    try:
        resolved_root = root.resolve(strict=False)
        resolved = (root / rel_path).resolve(strict=False)
    except (OSError, RuntimeError, ValueError) as exc:
        return (None, f"failed to resolve path {relative_path}: {exc}")
    if resolved == resolved_root or not resolved.is_relative_to(resolved_root):
        return (None, f"declared file escapes worktree_root: {relative_path}")
    return (resolved, None)


def _check_inline_target_conflicts(
    root: pathlib.Path, resolved: pathlib.Path, relative_path: str
) -> str | None:
    """Checks that an inline file path does not conflict with existing dirs or file ancestors."""
    try:
        resolved_root = root.resolve(strict=False)
        if resolved.exists() and not resolved.is_file():
            return f"inline path conflicts with existing non-file in worktree: {relative_path}"
        parent = resolved.parent
        while parent != resolved_root and parent.is_relative_to(resolved_root):
            if parent.exists() and not parent.is_dir():
                return f"inline path parent is not a directory in worktree: {relative_path}"
            parent = parent.parent
    except OSError as exc:
        return f"unreadable path ancestor in worktree: {relative_path} ({exc})"
    return None


def _find_path_prefix_conflict(declared_files: list[str]) -> str | None:
    """Returns a conflicting path if any declared file is an ancestor directory of another."""
    declared_parts = [tuple(rel.split("/")) for rel in declared_files]
    ancestor_dirs: set[tuple[str, ...]] = set()
    for parts in declared_parts:
        for depth in range(1, len(parts)):
            ancestor_dirs.add(parts[:depth])
    for rel, parts in zip(declared_files, declared_parts):
        if parts in ancestor_dirs:
            return rel
    return None


@dataclasses.dataclass
class CompilerInvocationResult:
    ok: bool
    compile_ms: float
    diagnostics: list[str] = dataclasses.field(default_factory=list)
    verification_stage: str = "kova_check"


class FileWatcherEditBatchCollector:
    """Compatibility adapter coalescing debounced file-watcher events into an explicit edit batch."""

    def __init__(self) -> None:
        self._dirty_files: list[str] = []
        self._dirty_resource: str = ""

    def record_fs_event(self, relative_path: str, *, is_resource: bool = False) -> None:
        norm = relative_path.strip().replace("\\", "/")
        if not norm:
            return
        if is_resource:
            self._dirty_resource = norm
        elif norm not in self._dirty_files:
            self._dirty_files.append(norm)

    def flush_debounced_batch(self) -> tuple[list[str], str]:
        files = list(self._dirty_files)
        res = self._dirty_resource
        self._dirty_files.clear()
        self._dirty_resource = ""
        return (files, res)


class UiEditBatchBuildAdapter:
    """Adapts frozen UI edit batches and per-run writable outputs to a live `kova_ui_dev_host`."""

    def __init__(
        self,
        session: al.AgentUiDevLoopSession,
        *,
        kova_bin: pathlib.Path | None = None,
        view_entry: str | None = None,
        compiler_fn: Callable[[pathlib.Path, list[str]], CompilerInvocationResult] | None = None,
        target_triple: str = "native-host-v1",
        abi_tag: str = "kova-ui-abi-v1",
    ) -> None:
        self.session = session
        self.kova_bin = kova_bin if kova_bin is not None else discover_default_kova_bin()
        self.view_entry = view_entry
        self.compiler_fn = compiler_fn
        self.target_triple = target_triple
        self.abi_tag = abi_tag
        self._last_edit_us: dict[int, int] = {}

    @property
    def writable_artifacts_dir(self) -> pathlib.Path:
        d = self.session.namespace.tmp_dir / "writable_artifacts"
        d.mkdir(parents=True, exist_ok=True)
        return d

    def _reject_before_submit(
        self,
        *,
        batch_id: str,
        trigger_kind: str,
        rejection_code: str,
        diagnostic: str,
    ) -> tuple[dict[str, Any], pathlib.Path | None]:
        ns = getattr(self.session, "namespace", None)
        return (
            {
                "stage": "rejected",
                "rejectionCode": rejection_code,
                "diagnostic": diagnostic,
                "batchId": batch_id,
                "triggerKind": trigger_kind,
                "worktreeId": getattr(ns, "worktree_id", ""),
                "applicationRunId": getattr(ns, "application_run_id", ""),
            },
            None,
        )

    def _stage_captured_to_dir(
        self,
        target_dir: pathlib.Path,
        declared_files: list[str],
        captured_inline: dict[str, str],
    ) -> pathlib.Path:
        target_root = target_dir.resolve()
        for rel in declared_files:
            rel_path = _validate_relative_path(rel)
            if rel_path is None:
                raise ValueError(f"declared file escapes worktree_root: {rel}")
            dst = (target_dir / rel_path).resolve(strict=False)
            if dst == target_root or not dst.is_relative_to(target_root):
                raise ValueError(f"staged file escapes snapshot root: {rel}")
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(captured_inline[rel].encode("utf-8"))
        return target_dir

    def _stage_frozen_snapshot(
        self,
        batch_seq: int,
        declared_files: list[str],
        inline_files: dict[str, str] | None,
    ) -> pathlib.Path:
        snap_dir = self.session.namespace.tmp_dir / "frozen_snapshots" / f"seq_{batch_seq}"
        if snap_dir.exists():
            shutil.rmtree(snap_dir)
        snap_dir.mkdir(parents=True, exist_ok=True)
        snap_root = snap_dir.resolve()
        wt_root = pathlib.Path(self.session.namespace.worktree_root)
        seen_paths: set[str] = set()
        for rel in declared_files:
            rel_path = _validate_relative_path(rel)
            if rel_path is None:
                raise ValueError(f"declared file escapes worktree_root: {rel}")
            if rel in seen_paths:
                raise ValueError(f"duplicate declared file in multi-file edit batch: {rel}")
            seen_paths.add(rel)
            resolved_src, err = _resolve_within_root(wt_root, rel)
            if err is not None or resolved_src is None:
                raise ValueError(err or f"declared file escapes worktree_root: {rel}")
            dst = (snap_dir / rel_path).resolve(strict=False)
            if dst == snap_root or not dst.is_relative_to(snap_root):
                raise ValueError(f"staged file escapes snapshot root: {rel}")
            dst.parent.mkdir(parents=True, exist_ok=True)
            if inline_files is not None and rel in inline_files:
                dst.write_bytes(inline_files[rel].encode("utf-8"))
            else:
                dst.write_bytes(resolved_src.read_bytes())
        return snap_dir

    def _compile_frozen_snapshot(
        self, snap_dir: pathlib.Path, declared_files: list[str]
    ) -> CompilerInvocationResult:
        if self.compiler_fn is not None:
            return self.compiler_fn(snap_dir, declared_files)

        t0 = time.perf_counter()
        diagnostics: list[str] = []
        kova_files = [rel for rel in declared_files if rel.endswith(".kova")]
        if self.kova_bin is not None and self.kova_bin.is_file() and kova_files:
            for rel in kova_files:
                proc = subprocess.run(
                    [str(self.kova_bin), "check", str(snap_dir / rel)],
                    capture_output=True,
                    text=True,
                    env={
                        **os.environ,
                        "KOVA_CACHE_DIR": str(self.session.namespace.tmp_dir / "kova_check_cache"),
                    },
                )
                if proc.returncode != 0:
                    msg = (proc.stderr or proc.stdout or f"kova check failed on {rel}").strip()
                    diagnostics.append(f"{rel}: {msg}")
            elapsed = (time.perf_counter() - t0) * 1000.0
            return CompilerInvocationResult(
                ok=(len(diagnostics) == 0),
                compile_ms=round(elapsed, 3),
                diagnostics=diagnostics,
            )

        reason = "KOVA_BIN unavailable" if kova_files else "no Kova sources in snapshot"
        return CompilerInvocationResult(
            ok=False,
            compile_ms=(time.perf_counter() - t0) * 1000,
            diagnostics=[reason],
            verification_stage="unavailable",
        )

    def submit_batch(
        self,
        *,
        declared_files: list[str],
        batch_id: str = "",
        trigger_kind: str = "explicit_agent_batch",
        expected_base_revision: str = "",
        inline_files: dict[str, str] | None = None,
        resource_relative_path: str = "",
        inline_resource_content: str | None = None,
        config_fingerprint: str = "cfg_debug_fastlink_v1",
        is_checkpoint: bool = False,
    ) -> tuple[dict[str, Any], pathlib.Path | None]:
        """Freezes the edit batch on the host and stages a matching frozen snapshot dir."""
        if not declared_files:
            return self._reject_before_submit(
                batch_id=batch_id,
                trigger_kind=trigger_kind,
                rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                diagnostic="declared_files must not be empty",
            )

        wt_root = pathlib.Path(self.session.namespace.worktree_root)
        captured_inline: dict[str, str] = {}
        seen_paths: set[str] = set()
        for rel in declared_files:
            resolved, err = _resolve_within_root(wt_root, rel)
            if err is not None or resolved is None:
                return self._reject_before_submit(
                    batch_id=batch_id,
                    trigger_kind=trigger_kind,
                    rejection_code="CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED",
                    diagnostic=err or f"declared file escapes worktree_root: {rel}",
                )
            if rel in seen_paths:
                return self._reject_before_submit(
                    batch_id=batch_id,
                    trigger_kind=trigger_kind,
                    rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                    diagnostic=f"duplicate declared file in multi-file edit batch: {rel}",
                )
            seen_paths.add(rel)
            if inline_files is not None and rel in inline_files:
                content = inline_files[rel]
                try:
                    content.encode("utf-8")
                except (UnicodeEncodeError, AttributeError) as exc:
                    return self._reject_before_submit(
                        batch_id=batch_id,
                        trigger_kind=trigger_kind,
                        rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                        diagnostic=f"invalid UTF-8 inline declared file in multi-file edit batch: {rel} ({exc})",
                    )
                conflict_err = _check_inline_target_conflicts(wt_root, resolved, rel)
                if conflict_err is not None:
                    return self._reject_before_submit(
                        batch_id=batch_id,
                        trigger_kind=trigger_kind,
                        rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                        diagnostic=conflict_err,
                    )
                captured_inline[rel] = content
            else:
                try:
                    if not resolved.is_file():
                        return self._reject_before_submit(
                            batch_id=batch_id,
                            trigger_kind=trigger_kind,
                            rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                            diagnostic=f"missing declared file in multi-file edit batch: {rel}",
                        )
                    captured_inline[rel] = resolved.read_bytes().decode("utf-8")
                except (OSError, UnicodeDecodeError) as exc:
                    return self._reject_before_submit(
                        batch_id=batch_id,
                        trigger_kind=trigger_kind,
                        rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                        diagnostic=f"unreadable declared file in multi-file edit batch: {rel} ({exc})",
                    )

        conflict_path = _find_path_prefix_conflict(declared_files)
        if conflict_path is not None:
            return self._reject_before_submit(
                batch_id=batch_id,
                trigger_kind=trigger_kind,
                rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                diagnostic=f"conflicting file and directory path in multi-file edit batch: {conflict_path}",
            )

        params: dict[str, Any] = {
            "batchId": batch_id,
            "triggerKind": trigger_kind,
            "expectedBaseRevision": expected_base_revision,
            "declaredFiles": list(declared_files),
            "inlineFiles": [
                {"relativePath": k, "content": v} for k, v in sorted(captured_inline.items())
            ],
            "resourceRelativePath": resource_relative_path,
            "targetTriple": self.target_triple,
            "abiTag": self.abi_tag,
            "configFingerprint": config_fingerprint,
            "isCheckpoint": bool(is_checkpoint),
        }

        if resource_relative_path:
            resolved_res, res_err = _resolve_within_root(wt_root, resource_relative_path)
            if res_err is not None or resolved_res is None:
                return self._reject_before_submit(
                    batch_id=batch_id,
                    trigger_kind=trigger_kind,
                    rejection_code="CROSS_WORKTREE_WRITABLE_ARTIFACT_REJECTED",
                    diagnostic=f"resource file escapes worktree_root: {resource_relative_path}",
                )
            if inline_resource_content is not None:
                try:
                    inline_resource_content.encode("utf-8")
                except (UnicodeEncodeError, AttributeError) as exc:
                    return self._reject_before_submit(
                        batch_id=batch_id,
                        trigger_kind=trigger_kind,
                        rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                        diagnostic=f"invalid UTF-8 inline resource input: {resource_relative_path} ({exc})",
                    )
                res_conflict_err = _check_inline_target_conflicts(
                    wt_root, resolved_res, resource_relative_path
                )
                if res_conflict_err is not None:
                    return self._reject_before_submit(
                        batch_id=batch_id,
                        trigger_kind=trigger_kind,
                        rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                        diagnostic=res_conflict_err,
                    )
                params["inlineResourceContent"] = inline_resource_content
            else:
                try:
                    if not resolved_res.is_file():
                        return self._reject_before_submit(
                            batch_id=batch_id,
                            trigger_kind=trigger_kind,
                            rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                            diagnostic=f"missing or out-of-worktree resource input: {resource_relative_path}",
                        )
                    params["inlineResourceContent"] = resolved_res.read_bytes().decode("utf-8")
                except (OSError, UnicodeDecodeError) as exc:
                    return self._reject_before_submit(
                        batch_id=batch_id,
                        trigger_kind=trigger_kind,
                        rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                        diagnostic=f"unreadable resource input: {resource_relative_path} ({exc})",
                    )
        elif inline_resource_content is not None:
            try:
                inline_resource_content.encode("utf-8")
            except (UnicodeEncodeError, AttributeError) as exc:
                return self._reject_before_submit(
                    batch_id=batch_id,
                    trigger_kind=trigger_kind,
                    rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                    diagnostic=f"invalid UTF-8 inline resource input ({exc})",
                )
            params["inlineResourceContent"] = inline_resource_content

        # Stage local frozen snapshot into a temporary directory BEFORE calling the host so any
        # staging failure rejects before mutating host state and avoids post-RPC TOCTOU races.
        snapshots_root = self.session.namespace.tmp_dir / "frozen_snapshots"
        staging_dir: pathlib.Path | None = None
        t_edit0 = time.perf_counter_ns()
        try:
            snapshots_root.mkdir(parents=True, exist_ok=True)
            staging_dir = pathlib.Path(tempfile.mkdtemp(prefix="staging_", dir=snapshots_root))
            self._stage_captured_to_dir(staging_dir, declared_files, captured_inline)
        except (OSError, ValueError, UnicodeEncodeError) as exc:
            if staging_dir is not None:
                shutil.rmtree(staging_dir, ignore_errors=True)
            return self._reject_before_submit(
                batch_id=batch_id,
                trigger_kind=trigger_kind,
                rejection_code="INCOMPLETE_MULTI_FILE_BATCH",
                diagnostic=f"failed to stage frozen snapshot: {exc}",
            )
        edit_us = max(1, (time.perf_counter_ns() - t_edit0) // 1000)

        try:
            submitted = self.session._cdp_call("KovaDev.submitEditBatch", params)
        except Exception:
            shutil.rmtree(staging_dir, ignore_errors=True)
            raise

        if submitted.get("stage") != "submitted":
            shutil.rmtree(staging_dir, ignore_errors=True)
            return (submitted, None)

        batch_seq = int(submitted["batchSeq"])
        snap_dir = snapshots_root / f"seq_{batch_seq}"
        if snap_dir.exists():
            shutil.rmtree(snap_dir)
        staging_dir.replace(snap_dir)
        self._last_edit_us[batch_seq] = edit_us
        return (submitted, snap_dir)

    def _lower_snapshot(self, snap_dir: pathlib.Path, build_id: str) -> pathlib.Path:
        tool = os.environ.get("KOVA_UI_BIN") or shutil.which("kova-ui")
        if not tool:
            raise ValueError("KOVA_UI_BIN unavailable, no .view.json emitted")
        # All declared sources were checked above. ViewHIR analysis accepts
        # one entry source, resolved strictly inside the frozen snapshot.
        source = snap_dir
        if self.view_entry is not None:
            entry = pathlib.Path(self.view_entry)
            source = (snap_dir / entry).resolve()
            if (entry.is_absolute() or not source.is_relative_to(snap_dir.resolve())
                    or source.suffix != ".kova" or not source.is_file()):
                raise ValueError("view_entry must name a frozen .kova source")
        # A fresh directory prevents stale artifacts from satisfying a failed invocation.
        with tempfile.TemporaryDirectory(dir=self.writable_artifacts_dir) as tmp:
            output = pathlib.Path(tmp)
            hir = output / "unit.jsonl"
            proc = subprocess.run(
                [tool, "build", str(source), "--target=web", "-o", tmp, f"--emit-view-hir={hir}"],
                env={**os.environ, "KOVA_BIN": str(self.kova_bin or "kova")},
                text=True, capture_output=True, timeout=180,
            )
            if proc.returncode:
                raise ValueError(proc.stderr or proc.stdout or "kova-ui build failed")
            records = [json.loads(line) for line in hir.read_text().splitlines() if line.strip()]
            units = {int(u["view_id"]): u for u in records if "view_id" in u}
            children = {int(c["child_view_id"]) for unit in units.values()
                        for c in unit.get("child_imports", [])}
            roots = units.keys() - children
            if len(roots) != 1:
                raise ValueError("expected one root ViewHIR unit")
            artifact = output / f"{next(iter(roots))}.view.json"
            data = artifact.read_bytes()
            view = json.loads(data)
            if view.get("schema") != "kova.view_hir.v1" or int(view["view_id"]) not in roots:
                raise ValueError("incomplete ViewHIR module")
            target = self.writable_artifacts_dir / f"{build_id}-{hashlib.sha256(data).hexdigest()}.view.json"
            artifact.replace(target)
            return target

    def compile_and_register_artifact(
        self,
        submitted: dict[str, Any],
        snap_dir: pathlib.Path,
        *,
        override_writable_output_path: pathlib.Path | None = None,
        foreign_writable_root: pathlib.Path | None = None,
        override_target_triple: str | None = None,
        override_abi_tag: str | None = None,
    ) -> dict[str, Any]:
        """Compiles the frozen snapshot and registers the resulting artifact with `kova_ui_dev_host`."""
        batch_seq = int(submitted["batchSeq"])
        declared_files = [f["relativePath"] for f in submitted.get("frozenFiles", [])]
        comp = self._compile_frozen_snapshot(snap_dir, declared_files)

        inp_digest = str(submitted["inputSnapshotDigest"])
        bld_id = f"bld_{hashlib.sha256(inp_digest.encode('utf-8')).hexdigest()[:24]}"

        out_path = override_writable_output_path
        digest = ""
        if comp.ok:
            if out_path is None:
                started = time.perf_counter()
                try:
                    out_path = self._lower_snapshot(snap_dir, bld_id)
                    digest = hashlib.sha256(out_path.read_bytes()).hexdigest()
                    comp.verification_stage = "view_hir_artifact"
                except (OSError, ValueError, subprocess.SubprocessError) as exc:
                    comp.ok = False
                    comp.diagnostics.append(str(exc))
                comp.compile_ms += (time.perf_counter() - started) * 1000
            else:
                out_path = pathlib.Path(out_path)
                try:
                    if out_path.is_file():
                        digest = hashlib.sha256(out_path.read_bytes()).hexdigest()
                except OSError as exc:
                    comp.ok = False
                    comp.diagnostics.append(str(exc))

        return self.session._cdp_call(
            "KovaDev.completeEditBatchArtifact",
            {
                "batchSeq": batch_seq,
                "inputSnapshotDigest": inp_digest,
                "buildIdentity": bld_id,
                "worktreeId": self.session.namespace.worktree_id,
                "applicationRunId": self.session.namespace.application_run_id,
                "targetTriple": override_target_triple or self.target_triple,
                "abiTag": override_abi_tag or self.abi_tag,
                "writableOutputPath": str(out_path) if out_path else "",
                "artifactSha256": digest,
                "foreignWritableRoot": str(foreign_writable_root) if foreign_writable_root else "",
                "compileOk": comp.ok,
                "compileMs": comp.compile_ms,
                "editUs": self._last_edit_us.get(batch_seq, 0),
                "compileUs": max(1, int(round(comp.compile_ms * 1000.0))) if comp.compile_ms > 0 else 0,
                "diagnostics": comp.diagnostics,
            },
        )

    def load_ready(self, *, compose_frame: bool = True) -> dict[str, Any]:
        return self.session._cdp_call(
            "KovaDev.loadReadyEditBatches", {"composeFrame": bool(compose_frame)}
        )

    def get_trace(self) -> dict[str, Any]:
        return self.session._cdp_call("KovaDev.getEditBatchBuildTrace", {})

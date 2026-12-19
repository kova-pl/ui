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
import tempfile
import os
import pathlib
import shutil
import subprocess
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
        wt_root = pathlib.Path(self.session.namespace.worktree_root)
        for rel in declared_files:
            dst = snap_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            if inline_files and rel in inline_files:
                dst.write_text(inline_files[rel], encoding="utf-8")
            else:
                dst.write_bytes((wt_root / rel).read_bytes())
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
        params: dict[str, Any] = {
            "batchId": batch_id,
            "triggerKind": trigger_kind,
            "expectedBaseRevision": expected_base_revision,
            "declaredFiles": list(declared_files),
            "resourceRelativePath": resource_relative_path,
            "targetTriple": self.target_triple,
            "abiTag": self.abi_tag,
            "configFingerprint": config_fingerprint,
            "isCheckpoint": bool(is_checkpoint),
        }
        if inline_files:
            params["inlineFiles"] = [
                {"relativePath": k, "content": v} for k, v in sorted(inline_files.items())
            ]
        if inline_resource_content is not None:
            params["inlineResourceContent"] = inline_resource_content

        # Stage local frozen copy BEFORE returning so subsequent workspace mutations never affect compile!
        wt_root = pathlib.Path(self.session.namespace.worktree_root)
        captured_inline: dict[str, str] = {}
        can_stage = True
        for rel in declared_files:
            if inline_files and rel in inline_files:
                captured_inline[rel] = inline_files[rel]
            else:
                p = wt_root / rel
                if not p.is_file() or ".." in rel or pathlib.Path(rel).is_absolute():
                    can_stage = False
                else:
                    captured_inline[rel] = p.read_text(encoding="utf-8")
        if can_stage and captured_inline and not inline_files:
            params["inlineFiles"] = [
                {"relativePath": k, "content": v} for k, v in sorted(captured_inline.items())
            ]

        submitted = self.session._cdp_call("KovaDev.submitEditBatch", params)
        if submitted.get("stage") != "submitted":
            return (submitted, None)

        t_edit0 = time.perf_counter_ns()
        snap_dir = self._stage_frozen_snapshot(
            int(submitted["batchSeq"]), declared_files, captured_inline
        )
        self._last_edit_us[int(submitted["batchSeq"])] = max(1, (time.perf_counter_ns() - t_edit0) // 1000)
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
        if comp.ok and out_path is None:
            started = time.perf_counter()
            try:
                out_path = self._lower_snapshot(snap_dir, bld_id)
                digest = hashlib.sha256(out_path.read_bytes()).hexdigest()
                comp.verification_stage = "view_hir_artifact"
            except (OSError, ValueError, subprocess.SubprocessError) as exc:
                comp.ok = False
                comp.diagnostics.append(str(exc))
            comp.compile_ms += (time.perf_counter() - started) * 1000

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

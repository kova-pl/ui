#!/usr/bin/env python3
"""KOV-628 (UI W5): Version-associated screenshot, action, provenance & latency evidence bundle.

Provides:
  - Atomic immutable staging + fsync + read-only publication of UI verification evidence bundles
  - Full 9-axis attribution: (worktree_id, application_run_id, source_revision, build_identity,
    code_epoch, state_revision, target_id, frame_id, preceding_actions)
  - Frozen N4 source provenance snapshots immune to subsequent workspace file edits
  - Anti-false-pass gate: disconnected, interrupted, cancelled, quota-truncated, missing/corrupt
    artifact, or mismatched identity/environment runs can NEVER be recorded or read as `passed`
  - Raw JSONL + CSV `edit_to_image` and `input_to_image` latency traces (including failures & fallbacks)
  - Failure-point indexing (`index_failure_points`) and same-fixture visual PNG RGBA + DOM/AX diffing
"""

from __future__ import annotations

import csv
import dataclasses
import hashlib
import io
import json
import math
import os
import pathlib
import platform
import secrets
import shutil
import stat
import sys
import struct
import time
import zlib
from typing import Any


EVIDENCE_SCHEMA = "kova.ui.evidence_bundle.v1"
REQUIRED_TREES_ARTIFACT = "trees/dom_ax_snapshot.json"
FROZEN_PROVENANCE_ARTIFACT = "provenance/frozen_n4_provenance.json"


def _resolve_bundle_artifact_path(
    bundle_root_resolved: pathlib.Path,
    rel_path: Any,
) -> tuple[pathlib.Path | None, str | None]:
    """Validates that `rel_path` is a safe relative path whose resolved target stays inside `bundle_root_resolved`.

    Rejects non-strings, empty paths, null bytes, absolute paths, path traversal (`..`),
    and symlinks resolving outside (or equal to) the bundle root without reading the target.
    """
    if not isinstance(rel_path, str) or not rel_path or "\x00" in rel_path:
        return None, "invalid_artifact_path"
    if (
        rel_path.startswith(("/", "\\"))
        or pathlib.Path(rel_path).is_absolute()
        or pathlib.PurePosixPath(rel_path).is_absolute()
        or pathlib.PureWindowsPath(rel_path).is_absolute()
        or bool(pathlib.PureWindowsPath(rel_path).drive)
    ):
        return None, "absolute_artifact_path"
    posix_parts = pathlib.PurePosixPath(rel_path).parts
    win_parts = pathlib.PureWindowsPath(rel_path).parts
    if ".." in posix_parts or ".." in win_parts:
        return None, "path_traversal_artifact_path"
    if not posix_parts or posix_parts == (".",):
        return None, "invalid_artifact_path"
    try:
        candidate = (bundle_root_resolved / rel_path).resolve()
    except (OSError, RuntimeError, ValueError):
        return None, "invalid_artifact_path"
    if candidate == bundle_root_resolved or not candidate.is_relative_to(bundle_root_resolved):
        return None, "artifact_path_outside_bundle"
    return candidate, None


@dataclasses.dataclass(frozen=True)
class EvidenceIdentity:
    worktree_id: str
    worktree_root: str
    application_run_id: str
    source_revision: str
    build_identity: str
    code_epoch: int
    state_revision: int
    target_id: str
    cdp_session_id: str
    frame_id: int
    fixture_id: str = "default_fixture"


@dataclasses.dataclass(frozen=True)
class EnvironmentFingerprint:
    os_name: str
    os_release: str
    backend: str
    graphics_session: str
    device_scale_factor: float = 1.0
    client_version: str = "PinnedAgentCdpClient@1.0.0"

    @staticmethod
    def capture_current(
        backend: str = "macos_appkit" if sys.platform == "darwin" else "gtk4",
        graphics_session: str = "headless_or_display",
        device_scale_factor: float = 1.0,
        client_version: str = "PinnedAgentCdpClient@1.0.0",
    ) -> "EnvironmentFingerprint":
        return EnvironmentFingerprint(
            os_name=platform.system().lower(),
            os_release=platform.release(),
            backend=backend,
            graphics_session=graphics_session,
            device_scale_factor=float(device_scale_factor),
            client_version=client_version,
        )


@dataclasses.dataclass(frozen=True)
class ActionRecord:
    seq: int
    action_kind: str  # click | fill | scroll | reload | wait_for_build
    selector_or_target: str
    payload_summary: str
    outcome: str  # delivered | rejected | failed | cancelled
    frame_id_after: int
    duration_ms: float
    fallback_used: str = "none"


@dataclasses.dataclass(frozen=True)
class StageLatencyRecord:
    trace_kind: str  # edit_to_image | input_to_image
    step_id: str
    build_identity: str
    code_epoch: int
    frame_id: int
    status: str  # ok | failed | fallback | cancelled
    fallback_strategy: str  # none | conservative_module_reload | clean_reset_rebuild | lkg_restart
    compile_ms: float
    publish_ms: float
    capture_ms: float
    total_ms: float
    error_code: str = ""


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _fsync_write_bytes(path: pathlib.Path, payload: bytes) -> dict[str, Any]:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(str(path), os.O_WRONLY | os.O_CREAT | os.O_TRUNC | getattr(os, "O_BINARY", 0), 0o600)
    try:
        os.write(fd, payload)
        os.fsync(fd)
    finally:
        os.close(fd)
    return {
        "size_bytes": len(payload),
        "sha256": _sha256_bytes(payload),
    }


def _freeze_provenance_entries(
    raw_provenance: list[dict[str, Any]],
    worktree_root: str,
    source_revision: str,
    build_identity: str,
) -> list[dict[str, Any]]:
    """Freezes exact source line text & file SHA-256 at capture time so subsequent edits
    in `worktree_root` can NEVER retroactively alter saved screenshot provenance!
    """
    frozen: list[dict[str, Any]] = []
    wt_root_path = pathlib.Path(worktree_root) if worktree_root else None
    file_cache: dict[str, tuple[str, list[str]]] = {}

    for entry in raw_provenance:
        item = dict(entry)
        item["captured_source_revision"] = source_revision
        item["captured_build_identity"] = build_identity
        file_val = item.get("file")
        line_no = item.get("line")
        if item.get("status") == "resolved" and file_val:
            fpath = pathlib.Path(str(file_val))
            if not fpath.is_absolute() and wt_root_path is not None:
                fpath = wt_root_path / fpath
            key = str(fpath)
            if key not in file_cache and fpath.is_file():
                raw_bytes = fpath.read_bytes()
                file_cache[key] = (
                    _sha256_bytes(raw_bytes),
                    raw_bytes.decode("utf-8", errors="replace").splitlines(),
                )
            if key in file_cache:
                f_sha, f_lines = file_cache[key]
                item["frozen_file_sha256"] = f_sha
                if isinstance(line_no, int) and 1 <= line_no <= len(f_lines):
                    item["frozen_snippet"] = f_lines[line_no - 1]
                else:
                    item.setdefault("frozen_snippet", "")
            else:
                item["frozen_file_sha256"] = None
                item.setdefault("frozen_snippet", "")
        else:
            item["status"] = "missing"
            item["file"] = None
            item["line"] = None
            item["column"] = None
            item["frozen_file_sha256"] = None
            item["frozen_snippet"] = None
        frozen.append(item)
    return frozen


def _make_tree_writable_for_cleanup(root: pathlib.Path) -> None:
    if not root.exists():
        return
    for dirpath, _, filenames in os.walk(root):
        dp = pathlib.Path(dirpath)
        try:
            dp.chmod(0o700)
        except OSError:
            pass
        for fn in filenames:
            try:
                (dp / fn).chmod(0o600)
            except OSError:
                pass


def _lock_tree_readonly(root: pathlib.Path) -> None:
    for dirpath, _, filenames in os.walk(root):
        dp = pathlib.Path(dirpath)
        for fn in filenames:
            try:
                (dp / fn).chmod(stat.S_IRUSR | stat.S_IRGRP | stat.S_IROTH)
            except OSError:
                pass


def save_evidence_bundle(
    evidence_root: str | pathlib.Path,
    *,
    bundle_id: str,
    identity: EvidenceIdentity,
    environment: EnvironmentFingerprint,
    screenshot_png: bytes | None,
    dom_tree: dict[str, Any] | None,
    ax_tree: dict[str, Any] | None,
    provenance: list[dict[str, Any]],
    preceding_actions: list[ActionRecord],
    stage_latencies: list[StageLatencyRecord],
    logs: list[str] | None = None,
    diagnostics: list[dict[str, Any]] | None = None,
    assertion_passed: bool = True,
    failure_stage: str = "",
    failure_code: str = "",
    failure_message: str = "",
    disconnected: bool = False,
    interrupted: bool = False,
    cancelled: bool = False,
    quota_max_bytes: int = 256 * 1024 * 1024,
) -> dict[str, Any]:
    """Atomically writes and seals an immutable version-bound evidence bundle."""
    root = pathlib.Path(evidence_root)
    root.mkdir(parents=True, exist_ok=True)
    final_dir = root / bundle_id
    if final_dir.exists():
        raise FileExistsError(f"IMMUTABLE_BUNDLE_EXISTS: {final_dir}")

    staging_dir = root / f".staging_{bundle_id}_{os.getpid()}_{secrets.token_hex(4)}"
    staging_dir.mkdir(parents=True, exist_ok=False)

    artifacts: dict[str, dict[str, Any]] = {}
    missing_artifacts: list[str] = []
    truncated_artifacts: list[str] = []
    used_bytes = 0

    def stage_artifact(rel_path: str, data: bytes) -> bool:
        nonlocal used_bytes
        if used_bytes + len(data) > quota_max_bytes:
            truncated_artifacts.append(rel_path)
            return False
        meta = _fsync_write_bytes(staging_dir / rel_path, data)
        artifacts[rel_path] = meta
        used_bytes += int(meta["size_bytes"])
        return True

    try:
        # 1. Screenshot PNG
        screenshot_rel = f"screenshots/frame_{identity.frame_id}.png"
        valid_screenshot = False
        if isinstance(screenshot_png, (bytes, bytearray)) and screenshot_png:
            try:
                shot_w, shot_h, _ = decode_png_rgba(bytes(screenshot_png))
                valid_screenshot = shot_w > 0 and shot_h > 0
            except (ValueError, struct.error, zlib.error):
                valid_screenshot = False
        if valid_screenshot:
            stage_artifact(screenshot_rel, bytes(screenshot_png))
        else:
            missing_artifacts.append(screenshot_rel)

        # 2. DOM + AX semantic trees
        if isinstance(dom_tree, dict) and isinstance(ax_tree, dict):
            trees_payload = json.dumps(
                {"dom": dom_tree, "ax": ax_tree}, indent=2, sort_keys=True
            ).encode("utf-8") + b"\n"
            stage_artifact(REQUIRED_TREES_ARTIFACT, trees_payload)
        else:
            missing_artifacts.append(REQUIRED_TREES_ARTIFACT)

        # 3. Frozen N4 source provenance
        frozen_prov = _freeze_provenance_entries(
            provenance,
            identity.worktree_root,
            identity.source_revision,
            identity.build_identity,
        )
        stage_artifact(
            FROZEN_PROVENANCE_ARTIFACT,
            (json.dumps(frozen_prov, indent=2, sort_keys=True) + "\n").encode("utf-8"),
        )

        # 4. Preceding action trace, logs, diagnostics & environment
        actions_json = [dataclasses.asdict(a) for a in preceding_actions]
        stage_artifact(
            "actions/preceding_actions.json",
            (json.dumps(actions_json, indent=2, sort_keys=True) + "\n").encode("utf-8"),
        )
        stage_artifact(
            "logs/diagnostics_and_logs.json",
            (
                json.dumps(
                    {"logs": logs or [], "diagnostics": diagnostics or []},
                    indent=2,
                    sort_keys=True,
                )
                + "\n"
            ).encode("utf-8"),
        )
        stage_artifact(
            "env/environment.json",
            (json.dumps(dataclasses.asdict(environment), indent=2, sort_keys=True) + "\n").encode(
                "utf-8"
            ),
        )

        # 5. Raw JSONL & CSV stage latency traces (edit_to_image & input_to_image + failures/fallbacks)
        jsonl_lines = [
            json.dumps(dataclasses.asdict(rec), sort_keys=True) for rec in stage_latencies
        ]
        stage_artifact(
            "timings/raw_stage_trace.jsonl",
            ("\n".join(jsonl_lines) + ("\n" if jsonl_lines else "")).encode("utf-8"),
        )

        csv_cols = [
            "trace_kind",
            "step_id",
            "build_identity",
            "code_epoch",
            "frame_id",
            "status",
            "fallback_strategy",
            "compile_ms",
            "publish_ms",
            "capture_ms",
            "total_ms",
            "error_code",
        ]
        sio = io.StringIO()
        writer = csv.DictWriter(sio, fieldnames=csv_cols, lineterminator="\n")
        writer.writeheader()
        for rec in stage_latencies:
            writer.writerow(dataclasses.asdict(rec))
        stage_artifact("timings/stage_latencies.csv", sio.getvalue().encode("utf-8"))

        # 6. Strict Anti-False-Pass Verdict Adjudication (KOV-628)
        quota_truncated = len(truncated_artifacts) > 0
        if quota_truncated:
            verdict = "failed_quota_truncated"
            eff_stage = failure_stage or "evidence_publish"
            eff_code = failure_code or "EVIDENCE_QUOTA_TRUNCATED"
        elif missing_artifacts:
            verdict = "failed_missing_artifact"
            eff_stage = failure_stage or "capture_or_tree"
            eff_code = failure_code or "MISSING_REQUIRED_ARTIFACT"
        elif disconnected or interrupted or cancelled:
            verdict = "failed_incomplete_run"
            eff_stage = failure_stage or "transport_or_lifecycle"
            eff_code = failure_code or (
                "CLIENT_DISCONNECTED" if disconnected else "RUN_INTERRUPTED_OR_CANCELLED"
            )
        elif not assertion_passed:
            verdict = "failed_assertion"
            eff_stage = failure_stage or "verification"
            eff_code = failure_code or "ASSERTION_FAILED"
        else:
            verdict = "passed"
            eff_stage = ""
            eff_code = ""

        manifest = {
            "schema": EVIDENCE_SCHEMA,
            "bundle_id": bundle_id,
            "created_at_ns": time.time_ns(),
            "verdict": verdict,
            "passed": (verdict == "passed"),
            "identity": dataclasses.asdict(identity),
            "environment": dataclasses.asdict(environment),
            "completeness": {
                "disconnected": bool(disconnected),
                "interrupted": bool(interrupted),
                "cancelled": bool(cancelled),
                "quota_truncated": quota_truncated,
                "quota_max_bytes": quota_max_bytes,
                "total_bundle_bytes": used_bytes,
                "missing_artifacts": missing_artifacts,
                "truncated_artifacts": truncated_artifacts,
            },
            "failure": {
                "stage": eff_stage,
                "code": eff_code,
                "message": failure_message,
            },
            "primary_screenshot": screenshot_rel if screenshot_rel in artifacts else None,
            "preceding_action_count": len(preceding_actions),
            "artifacts": artifacts,
        }
        _fsync_write_bytes(
            staging_dir / "bundle-manifest.json",
            (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8"),
        )
        _lock_tree_readonly(staging_dir)
        os.replace(str(staging_dir), str(final_dir))
        return manifest
    except Exception:
        _make_tree_writable_for_cleanup(staging_dir)
        shutil.rmtree(staging_dir, ignore_errors=True)
        raise


def verify_and_load_evidence_bundle(
    bundle_dir: str | pathlib.Path,
    *,
    expected_identity: dict[str, Any] | None = None,
    expected_environment: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Loads a saved evidence bundle and verifies SHA-256 integrity, completeness, and identity."""
    bdir = pathlib.Path(bundle_dir)
    bdir_resolved = bdir.resolve()
    mpath, manifest_path_err = _resolve_bundle_artifact_path(bdir_resolved, "bundle-manifest.json")
    if manifest_path_err is not None or mpath is None:
        return {
            "valid": False,
            "passed": False,
            "verdict": "failed_integrity_verification",
            "errors": [f"{manifest_path_err or 'invalid_artifact_path'}:bundle-manifest.json"],
            "manifest": None,
        }
    if not mpath.is_file():
        return {
            "valid": False,
            "passed": False,
            "verdict": "failed_missing_manifest",
            "errors": ["missing_bundle_manifest"],
            "manifest": None,
        }

    try:
        manifest = json.loads(mpath.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return {
            "valid": False,
            "passed": False,
            "verdict": "failed_integrity_verification",
            "errors": ["invalid_bundle_manifest_json"],
            "manifest": None,
        }
    if not isinstance(manifest, dict):
        return {
            "valid": False,
            "passed": False,
            "verdict": "failed_integrity_verification",
            "errors": ["invalid_bundle_manifest_type"],
            "manifest": None,
        }

    errors: list[str] = []
    if manifest.get("schema") != EVIDENCE_SCHEMA:
        errors.append("unsupported_schema")

    # 1. Verify every declared artifact stays inside bundle root and matches exact SHA-256 & byte size
    raw_artifacts = manifest.get("artifacts")
    if not isinstance(raw_artifacts, dict):
        errors.append("invalid_artifacts_manifest")
        artifacts: dict[str, Any] = {}
    else:
        artifacts = raw_artifacts

    verified_artifacts: dict[str, tuple[pathlib.Path, int]] = {}
    for rel_path, meta in artifacts.items():
        apath, path_err = _resolve_bundle_artifact_path(bdir_resolved, rel_path)
        if path_err is not None or apath is None:
            errors.append(f"{path_err}:{rel_path}")
            continue
        if not isinstance(meta, dict):
            errors.append(f"invalid_artifact_metadata:{rel_path}")
            continue
        if not apath.is_file():
            errors.append(f"missing_artifact_on_disk:{rel_path}")
            continue
        try:
            raw = apath.read_bytes()
        except OSError:
            errors.append(f"unreadable_artifact:{rel_path}")
            continue
        raw_size = meta.get("size_bytes", -1)
        try:
            expected_size = -1 if isinstance(raw_size, bool) else int(raw_size)
        except (TypeError, ValueError):
            expected_size = -1
        size_ok = len(raw) == expected_size
        if not size_ok:
            errors.append(f"size_mismatch:{rel_path}")
        expected_sha = meta.get("sha256")
        sha_ok = (
            isinstance(expected_sha, str)
            and bool(expected_sha)
            and _sha256_bytes(raw) == expected_sha
        )
        if not sha_ok:
            errors.append(f"sha256_mismatch:{rel_path}")
        if size_ok and sha_ok:
            verified_artifacts[rel_path] = (apath, len(raw))

    primary_screenshot = manifest.get("primary_screenshot")
    if primary_screenshot is not None:
        shot_path, shot_err = _resolve_bundle_artifact_path(bdir_resolved, primary_screenshot)
        if shot_err is not None or shot_path is None:
            errors.append(f"unsafe_primary_screenshot:{shot_err}:{primary_screenshot}")
        elif primary_screenshot not in artifacts:
            errors.append(f"undeclared_primary_screenshot:{primary_screenshot}")

    # 2. Verify completeness flags & required artifacts (never allow poisoned/empty manifest to claim passed!)
    raw_comp = manifest.get("completeness")
    comp = raw_comp if isinstance(raw_comp, dict) else {}
    claims_passed = manifest.get("passed") is True or manifest.get("verdict") == "passed"
    if claims_passed:
        if manifest.get("passed") is not True or manifest.get("verdict") != "passed":
            errors.append("inconsistent_passed_verdict")
        if (
            comp.get("disconnected")
            or comp.get("interrupted")
            or comp.get("cancelled")
            or comp.get("quota_truncated")
            or comp.get("missing_artifacts")
            or comp.get("truncated_artifacts")
        ):
            errors.append("dishonest_passed_flag_on_incomplete_bundle")
        if not artifacts:
            errors.append("empty_artifacts_on_passed_bundle")
        if not isinstance(primary_screenshot, str) or not primary_screenshot:
            errors.append("missing_primary_screenshot_on_passed_bundle")
        elif primary_screenshot not in verified_artifacts:
            errors.append(f"unverified_primary_screenshot_on_passed_bundle:{primary_screenshot}")
        elif verified_artifacts[primary_screenshot][1] <= 0:
            errors.append(f"empty_primary_screenshot_on_passed_bundle:{primary_screenshot}")
        else:
            try:
                shot_w, shot_h, _ = decode_png_rgba(
                    verified_artifacts[primary_screenshot][0].read_bytes()
                )
                if shot_w <= 0 or shot_h <= 0:
                    errors.append(f"empty_primary_screenshot_on_passed_bundle:{primary_screenshot}")
            except (OSError, ValueError, struct.error, zlib.error):
                errors.append(f"invalid_primary_screenshot_on_passed_bundle:{primary_screenshot}")
        if REQUIRED_TREES_ARTIFACT not in verified_artifacts:
            errors.append(f"missing_required_artifact_on_passed_bundle:{REQUIRED_TREES_ARTIFACT}")
        elif verified_artifacts[REQUIRED_TREES_ARTIFACT][1] <= 0:
            errors.append(f"empty_required_artifact_on_passed_bundle:{REQUIRED_TREES_ARTIFACT}")
        else:
            try:
                trees_obj = json.loads(
                    verified_artifacts[REQUIRED_TREES_ARTIFACT][0].read_text(encoding="utf-8")
                )
            except (OSError, UnicodeDecodeError, json.JSONDecodeError):
                trees_obj = None
            if (
                not isinstance(trees_obj, dict)
                or not isinstance(trees_obj.get("dom"), dict)
                or not isinstance(trees_obj.get("ax"), dict)
            ):
                errors.append(
                    f"invalid_required_artifact_on_passed_bundle:{REQUIRED_TREES_ARTIFACT}"
                )

    # 3. Verify expected identity & environment when asserted by caller
    raw_ident = manifest.get("identity")
    ident = raw_ident if isinstance(raw_ident, dict) else {}
    if expected_identity:
        for k, exp_v in expected_identity.items():
            if ident.get(k) != exp_v:
                errors.append(f"identity_mismatch:{k}:expected={exp_v},actual={ident.get(k)}")

    raw_env = manifest.get("environment")
    env = raw_env if isinstance(raw_env, dict) else {}
    if expected_environment:
        for k, exp_v in expected_environment.items():
            if env.get(k) != exp_v:
                errors.append(f"environment_mismatch:{k}:expected={exp_v},actual={env.get(k)}")

    frozen_prov: list[dict[str, Any]] = []
    prov_path, prov_err = _resolve_bundle_artifact_path(
        bdir_resolved, FROZEN_PROVENANCE_ARTIFACT
    )
    if prov_err is not None:
        errors.append(f"unsafe_provenance_path:{prov_err}")
    elif prov_path is not None and prov_path.is_file():
        if FROZEN_PROVENANCE_ARTIFACT not in artifacts:
            errors.append("undeclared_provenance_artifact")
        elif FROZEN_PROVENANCE_ARTIFACT in verified_artifacts:
            try:
                loaded_prov = json.loads(prov_path.read_text(encoding="utf-8"))
                if isinstance(loaded_prov, list):
                    frozen_prov = [p for p in loaded_prov if isinstance(p, dict)]
            except (OSError, UnicodeDecodeError, json.JSONDecodeError):
                pass

    if errors:
        verdict = (
            "failed_identity_or_env_mismatch"
            if any(e.startswith(("identity_mismatch:", "environment_mismatch:")) for e in errors)
            else "failed_integrity_verification"
        )
        return {
            "valid": False,
            "passed": False,
            "verdict": verdict,
            "errors": errors,
            "manifest": manifest,
            "frozen_provenance": frozen_prov,
        }

    is_passed = (
        manifest.get("verdict") == "passed"
        and manifest.get("passed") is True
        and not comp.get("disconnected")
        and not comp.get("interrupted")
        and not comp.get("cancelled")
        and not comp.get("quota_truncated")
        and not comp.get("missing_artifacts")
        and not comp.get("truncated_artifacts")
        and isinstance(primary_screenshot, str)
        and bool(primary_screenshot)
        and primary_screenshot in verified_artifacts
        and REQUIRED_TREES_ARTIFACT in verified_artifacts
    )
    return {
        "valid": True,
        "passed": is_passed,
        "verdict": str(manifest.get("verdict", "failed")),
        "errors": [],
        "manifest": manifest,
        "frozen_provenance": frozen_prov,
    }


def _percentile(sorted_vals: list[float], pct: float) -> float:
    if not sorted_vals:
        return 0.0
    if len(sorted_vals) == 1:
        return sorted_vals[0]
    rank = (pct / 100.0) * (len(sorted_vals) - 1)
    lo = int(math.floor(rank))
    hi = int(math.ceil(rank))
    frac = rank - lo
    return round(sorted_vals[lo] * (1.0 - frac) + sorted_vals[hi] * frac, 4)


def summarize_stage_latencies(bundle_dir_or_csv: str | pathlib.Path) -> dict[str, Any]:
    """Independently computes `edit_to_image` and `input_to_image` statistics from CSV (+ JSONL cross-check),
    explicitly counting failures and fallbacks rather than silently dropping them.
    """
    p = pathlib.Path(bundle_dir_or_csv)
    csv_path = (p / "timings/stage_latencies.csv") if p.is_dir() else p
    jsonl_path = (p / "timings/raw_stage_trace.jsonl") if p.is_dir() else None

    rows: list[dict[str, Any]] = []
    with csv_path.open("r", encoding="utf-8", newline="") as f:
        for row in csv.DictReader(f):
            rows.append(row)

    if jsonl_path is not None and jsonl_path.is_file():
        jsonl_rows = [
            json.loads(ln) for ln in jsonl_path.read_text(encoding="utf-8").splitlines() if ln.strip()
        ]
        if len(jsonl_rows) != len(rows):
            raise ValueError("CSV vs JSONL trace row count mismatch")

    summary: dict[str, Any] = {}
    for kind in ("edit_to_image", "input_to_image"):
        sub = [r for r in rows if r["trace_kind"] == kind]
        totals = sorted(float(r["total_ms"]) for r in sub)
        ok_totals = sorted(float(r["total_ms"]) for r in sub if r["status"] in ("ok", "fallback"))
        summary[kind] = {
            "total_count": len(sub),
            "ok_count": sum(1 for r in sub if r["status"] == "ok"),
            "failed_count": sum(1 for r in sub if r["status"] in ("failed", "cancelled")),
            "fallback_count": sum(
                1 for r in sub if r["status"] == "fallback" or r["fallback_strategy"] != "none"
            ),
            "all_p50_ms": _percentile(totals, 50.0),
            "all_p95_ms": _percentile(totals, 95.0),
            "completed_p50_ms": _percentile(ok_totals, 50.0),
            "completed_p95_ms": _percentile(ok_totals, 95.0),
            "max_ms": max(totals) if totals else 0.0,
        }
    return summary


def index_failure_points(evidence_root: str | pathlib.Path) -> list[dict[str, Any]]:
    """Builds a structured failure index across all saved bundles under `evidence_root`."""
    root = pathlib.Path(evidence_root)
    failures: list[dict[str, Any]] = []
    if not root.is_dir():
        return failures

    for entry in sorted(root.iterdir()):
        if not entry.is_dir() or entry.name.startswith("."):
            continue
        loaded = verify_and_load_evidence_bundle(entry)
        if loaded["passed"]:
            continue
        raw_man = loaded.get("manifest")
        man = raw_man if isinstance(raw_man, dict) else {}
        raw_ident = man.get("identity")
        ident = raw_ident if isinstance(raw_ident, dict) else {}
        raw_fail = man.get("failure")
        fail = raw_fail if isinstance(raw_fail, dict) else {}
        shot_rel = man.get("primary_screenshot")
        shot_resolved, shot_err = (
            _resolve_bundle_artifact_path(entry.resolve(), shot_rel)
            if isinstance(shot_rel, str)
            else (None, "missing")
        )
        safe_shot_path = (
            str(entry / shot_rel) if (shot_err is None and shot_resolved is not None) else None
        )
        failures.append(
            {
                "bundle_id": man.get("bundle_id", entry.name),
                "bundle_dir": str(entry),
                "verdict": loaded["verdict"],
                "integrity_errors": loaded["errors"],
                "fixture_id": ident.get("fixture_id", ""),
                "build_identity": ident.get("build_identity", ""),
                "source_revision": ident.get("source_revision", ""),
                "target_id": ident.get("target_id", ""),
                "frame_id": ident.get("frame_id", 0),
                "failure_stage": fail.get("stage", ""),
                "failure_code": fail.get("code", ""),
                "failure_message": fail.get("message", ""),
                "screenshot_path": safe_shot_path,
                "provenance_locations": [
                    {
                        "node_id": p.get("node_id"),
                        "instance_id": p.get("instance_id"),
                        "file": p.get("file"),
                        "line": p.get("line"),
                        "frozen_snippet": p.get("frozen_snippet"),
                    }
                    for p in loaded.get("frozen_provenance", [])
                    if isinstance(p, dict) and p.get("status") == "resolved"
                ],
            }
        )
    return failures


def decode_png_rgba(png_bytes: bytes) -> tuple[int, int, bytes]:
    """Pure-Python RFC 2083 8-bit RGB/RGBA PNG decoder (filters 0..4)."""
    if len(png_bytes) < 24 or png_bytes[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("invalid PNG signature")
    pos = 8
    width = height = 0
    color_type = 6
    saw_ihdr = False
    first_chunk = True
    idat_chunks: list[bytes] = []
    while pos + 12 <= len(png_bytes):
        length = struct.unpack("!I", png_bytes[pos : pos + 4])[0]
        if pos + 12 + length > len(png_bytes):
            raise ValueError("truncated PNG chunk")
        ctype = png_bytes[pos + 4 : pos + 8]
        cdata = png_bytes[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if first_chunk:
            first_chunk = False
            if ctype != b"IHDR" or len(cdata) != 13:
                raise ValueError("invalid or empty PNG dimensions")
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(
                "!IIBBBBB", cdata
            )
            if width <= 0 or height <= 0:
                raise ValueError("invalid or empty PNG dimensions")
            if bit_depth != 8 or color_type not in (2, 6) or comp != 0 or filt != 0 or interlace != 0:
                raise ValueError(f"unsupported PNG IHDR: depth={bit_depth}, color={color_type}")
            saw_ihdr = True
        elif ctype == b"IHDR":
            raise ValueError("duplicate PNG IHDR")
        elif ctype == b"IDAT":
            idat_chunks.append(cdata)
        elif ctype == b"IEND":
            break

    if not saw_ihdr or width <= 0 or height <= 0:
        raise ValueError("invalid or empty PNG dimensions")
    if not idat_chunks:
        raise ValueError("missing PNG IDAT chunks")

    bpp = 4 if color_type == 6 else 3
    stride = width * bpp
    raw = zlib.decompress(b"".join(idat_chunks))
    expected_len = height * (1 + stride)
    if len(raw) < expected_len:
        raise ValueError("truncated PNG IDAT stream")

    out_rgba = bytearray(width * height * 4)
    prev_row = bytearray(stride)
    cur_row = bytearray(stride)

    def paeth(a: int, b: int, c: int) -> int:
        p = a + b - c
        pa = abs(p - a)
        pb = abs(p - b)
        pc = abs(p - c)
        if pa <= pb and pa <= pc:
            return a
        if pb <= pc:
            return b
        return c

    in_off = 0
    for y in range(height):
        ftype = raw[in_off]
        in_off += 1
        scan = raw[in_off : in_off + stride]
        in_off += stride
        for i in range(stride):
            left = cur_row[i - bpp] if i >= bpp else 0
            up = prev_row[i]
            up_left = prev_row[i - bpp] if i >= bpp else 0
            val = scan[i]
            if ftype == 0:
                cur_row[i] = val
            elif ftype == 1:
                cur_row[i] = (val + left) & 0xFF
            elif ftype == 2:
                cur_row[i] = (val + up) & 0xFF
            elif ftype == 3:
                cur_row[i] = (val + ((left + up) >> 1)) & 0xFF
            elif ftype == 4:
                cur_row[i] = (val + paeth(left, up, up_left)) & 0xFF
            else:
                raise ValueError(f"invalid PNG filter {ftype}")

        dst_base = y * width * 4
        if bpp == 4:
            out_rgba[dst_base : dst_base + stride] = cur_row
        else:
            for x in range(width):
                out_rgba[dst_base + x * 4 : dst_base + x * 4 + 3] = cur_row[x * 3 : x * 3 + 3]
                out_rgba[dst_base + x * 4 + 3] = 255
        prev_row[:] = cur_row

    return width, height, bytes(out_rgba)


def _flatten_dom_nodes(
    root_node: dict[str, Any], prov_by_inst: dict[str, dict[str, Any]]
) -> dict[str, dict[str, Any]]:
    indexed: dict[str, dict[str, Any]] = {}

    def walk(n: Any) -> None:
        if not isinstance(n, dict):
            raise ValueError("invalid DOM node")
        raw_attrs = n.get("attributes")
        if raw_attrs is None:
            raw_attrs = []
        elif not isinstance(raw_attrs, list):
            raise ValueError("invalid DOM node attributes")
        attrs = {str(raw_attrs[i]): str(raw_attrs[i + 1]) for i in range(0, len(raw_attrs) - 1, 2)}
        inst_id = attrs.get("data-kova-instance-id") or ""
        role = attrs.get("data-kova-role") or n.get("nodeName", "")
        name = attrs.get("data-kova-name") or ""
        key = inst_id if inst_id else f"{role}:{name}:{len(indexed)}"
        bid = n.get("backendNodeId", 0)
        if isinstance(bid, int) and not isinstance(bid, bool) and bid > 0:
            indexed[key] = {
                "key": key,
                "role": role,
                "name": name,
                "value": str(n.get("nodeValue", "")),
                "bounds": attrs.get("data-kova-bounds", ""),
                "enabled": attrs.get("data-kova-enabled", "true"),
                "focused": attrs.get("data-kova-focused", "false"),
                "provenance": prov_by_inst.get(inst_id),
            }
        children = n.get("children")
        if children is None:
            children = []
        elif not isinstance(children, list):
            raise ValueError("invalid DOM node children")
        for ch in children:
            walk(ch)

    walk(root_node)
    return indexed


def diff_evidence_bundles(
    bundle_a_dir: str | pathlib.Path,
    bundle_b_dir: str | pathlib.Path,
) -> dict[str, Any]:
    """Computes visual (RGBA pixel diff & bbox) and semantic (DOM/AX + N4 provenance) diffs
    between two evidence bundles captured on the same fixture.
    """
    dir_a = pathlib.Path(bundle_a_dir)
    dir_b = pathlib.Path(bundle_b_dir)
    load_a = verify_and_load_evidence_bundle(dir_a)
    load_b = verify_and_load_evidence_bundle(dir_b)
    if not load_a["valid"] or not load_b["valid"]:
        return {
            "comparable": False,
            "reason": "invalid_or_corrupt_bundle",
            "errors_a": load_a["errors"],
            "errors_b": load_b["errors"],
        }
    if not load_a["passed"] or not load_b["passed"]:
        return {
            "comparable": False,
            "reason": "non_passing_bundle",
            "verdict_a": load_a.get("verdict"),
            "verdict_b": load_b.get("verdict"),
        }

    man_a = load_a["manifest"]
    man_b = load_b["manifest"]
    ident_a = man_a.get("identity") if isinstance(man_a, dict) else None
    ident_b = man_b.get("identity") if isinstance(man_b, dict) else None
    if not isinstance(ident_a, dict) or not isinstance(ident_b, dict):
        return {
            "comparable": False,
            "reason": "missing_identity",
        }
    fix_a = ident_a.get("fixture_id")
    fix_b = ident_b.get("fixture_id")
    if fix_a != fix_b:
        return {
            "comparable": False,
            "reason": f"fixture_mismatch:{fix_a}!={fix_b}",
        }

    dir_a_resolved = dir_a.resolve()
    dir_b_resolved = dir_b.resolve()
    artifacts_a = man_a.get("artifacts") if isinstance(man_a.get("artifacts"), dict) else {}
    artifacts_b = man_b.get("artifacts") if isinstance(man_b.get("artifacts"), dict) else {}

    shot_rel_a = man_a.get("primary_screenshot")
    shot_rel_b = man_b.get("primary_screenshot")
    shot_a, err_shot_a = _resolve_bundle_artifact_path(dir_a_resolved, shot_rel_a)
    shot_b, err_shot_b = _resolve_bundle_artifact_path(dir_b_resolved, shot_rel_b)
    trees_path_a, err_trees_a = _resolve_bundle_artifact_path(
        dir_a_resolved, REQUIRED_TREES_ARTIFACT
    )
    trees_path_b, err_trees_b = _resolve_bundle_artifact_path(
        dir_b_resolved, REQUIRED_TREES_ARTIFACT
    )
    if (
        err_shot_a is not None
        or err_shot_b is not None
        or shot_a is None
        or shot_b is None
        or shot_rel_a not in artifacts_a
        or shot_rel_b not in artifacts_b
        or not shot_a.is_file()
        or not shot_b.is_file()
        or err_trees_a is not None
        or err_trees_b is not None
        or trees_path_a is None
        or trees_path_b is None
        or REQUIRED_TREES_ARTIFACT not in artifacts_a
        or REQUIRED_TREES_ARTIFACT not in artifacts_b
        or not trees_path_a.is_file()
        or not trees_path_b.is_file()
    ):
        return {
            "comparable": False,
            "reason": "missing_required_artifact",
        }

    # 1. Visual RGBA pixel comparison
    try:
        shot_bytes_a = shot_a.read_bytes()
        shot_bytes_b = shot_b.read_bytes()
    except OSError:
        return {
            "comparable": False,
            "reason": "missing_required_artifact",
        }
    if not shot_bytes_a or not shot_bytes_b:
        return {
            "comparable": False,
            "reason": "empty_screenshot",
        }
    try:
        wa, ha, rgba_a = decode_png_rgba(shot_bytes_a)
        wb, hb, rgba_b = decode_png_rgba(shot_bytes_b)
    except (ValueError, struct.error, zlib.error):
        return {
            "comparable": False,
            "reason": "invalid_screenshot_png",
        }
    if wa <= 0 or ha <= 0 or wb <= 0 or hb <= 0:
        return {
            "comparable": False,
            "reason": "empty_screenshot",
        }

    if (wa, ha) != (wb, hb):
        visual_diff: dict[str, Any] = {
            "dimensions_changed": True,
            "size_a": [wa, ha],
            "size_b": [wb, hb],
            "changed_pixels": max(wa * ha, wb * hb),
            "pixel_diff_ratio": 1.0,
            "diff_bounding_box": {"x": 0, "y": 0, "width": max(wa, wb), "height": max(ha, hb)},
        }
    else:
        changed = 0
        min_x, min_y = wa, ha
        max_x, max_y = -1, -1
        for y in range(ha):
            row_off = y * wa * 4
            for x in range(wa):
                p = row_off + x * 4
                if rgba_a[p : p + 4] != rgba_b[p : p + 4]:
                    changed += 1
                    if x < min_x:
                        min_x = x
                    if y < min_y:
                        min_y = y
                    if x > max_x:
                        max_x = x
                    if y > max_y:
                        max_y = y
        total_px = max(1, wa * ha)
        bbox = (
            {"x": 0, "y": 0, "width": 0, "height": 0}
            if changed == 0
            else {
                "x": min_x,
                "y": min_y,
                "width": max_x - min_x + 1,
                "height": max_y - min_y + 1,
            }
        )
        visual_diff = {
            "dimensions_changed": False,
            "size_a": [wa, ha],
            "size_b": [wb, hb],
            "changed_pixels": changed,
            "total_pixels": total_px,
            "pixel_diff_ratio": round(changed / total_px, 6),
            "diff_bounding_box": bbox,
        }

    # 2. Semantic DOM/AX + N4 source provenance comparison
    try:
        trees_a = json.loads(trees_path_a.read_text(encoding="utf-8"))
        trees_b = json.loads(trees_path_b.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError):
        return {
            "comparable": False,
            "reason": "invalid_dom_ax_snapshot",
        }
    if (
        not isinstance(trees_a, dict)
        or not isinstance(trees_b, dict)
        or not isinstance(trees_a.get("dom"), dict)
        or not isinstance(trees_b.get("dom"), dict)
        or not isinstance(trees_a.get("ax"), dict)
        or not isinstance(trees_b.get("ax"), dict)
    ):
        return {
            "comparable": False,
            "reason": "invalid_dom_ax_snapshot",
        }
    root_a = trees_a["dom"]["root"] if "root" in trees_a["dom"] else trees_a["dom"]
    root_b = trees_b["dom"]["root"] if "root" in trees_b["dom"] else trees_b["dom"]
    if not isinstance(root_a, dict) or not isinstance(root_b, dict):
        return {
            "comparable": False,
            "reason": "invalid_dom_ax_snapshot",
        }
    prov_a = {
        str(p.get("instance_id")): p
        for p in load_a.get("frozen_provenance", [])
        if isinstance(p, dict) and p.get("instance_id")
    }
    prov_b = {
        str(p.get("instance_id")): p
        for p in load_b.get("frozen_provenance", [])
        if isinstance(p, dict) and p.get("instance_id")
    }

    try:
        nodes_a = _flatten_dom_nodes(root_a, prov_a)
        nodes_b = _flatten_dom_nodes(root_b, prov_b)
    except ValueError:
        return {
            "comparable": False,
            "reason": "invalid_dom_ax_snapshot",
        }

    added = [nodes_b[k] for k in sorted(nodes_b.keys() - nodes_a.keys())]
    removed = [nodes_a[k] for k in sorted(nodes_a.keys() - nodes_b.keys())]
    modified: list[dict[str, Any]] = []
    for k in sorted(nodes_a.keys() & nodes_b.keys()):
        na, nb = nodes_a[k], nodes_b[k]
        changes = {}
        for field in ("role", "name", "value", "bounds", "enabled", "focused"):
            if na[field] != nb[field]:
                changes[field] = {"before": na[field], "after": nb[field]}
        if changes:
            modified.append(
                {
                    "key": k,
                    "changes": changes,
                    "provenance_before": na["provenance"],
                    "provenance_after": nb["provenance"],
                }
            )

    return {
        "comparable": True,
        "fixture_id": fix_a,
        "build_before": ident_a.get("build_identity", ""),
        "build_after": ident_b.get("build_identity", ""),
        "visual": visual_diff,
        "semantic": {
            "added_nodes": added,
            "removed_nodes": removed,
            "modified_nodes": modified,
        },
    }

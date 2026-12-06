#!/usr/bin/env python3
"""KOV-628 (UI W5): Version-bound, atomic, immutable UI verification evidence bundles.

Binds:
  (worktree_id, application_run_id, source_revision, build_identity,
   code_epoch, target_id, frame_id, actions[])
with:
  - frame.png (real PNG bytes, validated magic header + SHA-256)
  - dom_ax.json (DOM/AX snapshot)
  - provenance.json (source file/line provenance)
  - timings.json (stage timings)
  - bundle.json (atomic immutable manifest + SHA-256 checksums + verdict)

Guarantees:
  - Atomic directory materialization (temp staging -> os.replace)
  - Rejects incomplete, tampered, or version-disconnected bundles from being marked 'passed'
  - Failure-point indexing across bundles
  - Visual (pixel-diff bbox & ratio) + semantic (DOM/AX node diff) comparison between two bundles
"""

from __future__ import annotations

import hashlib
import io
import json
import os
import pathlib
import secrets
import shutil
import time
from typing import Any

from PIL import Image

REQUIRED_IDENTITY_FIELDS = (
    "worktree_id",
    "application_run_id",
    "source_revision",
    "build_identity",
    "code_epoch",
    "target_id",
    "frame_id",
)

PNG_MAGIC = b"\x89PNG\r\n\x1a\n"


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _validate_identity(identity: dict[str, Any]) -> list[str]:
    errors: list[str] = []
    for k in REQUIRED_IDENTITY_FIELDS:
        v = identity.get(k)
        if v is None or (isinstance(v, str) and not v.strip()):
            errors.append(f"missing_identity_field:{k}")
    if isinstance(identity.get("code_epoch"), int) and identity["code_epoch"] <= 0:
        errors.append("invalid_code_epoch")
    if isinstance(identity.get("frame_id"), int) and identity["frame_id"] <= 0:
        errors.append("invalid_frame_id")
    return errors


def write_evidence_bundle(
    bundles_root: pathlib.Path,
    *,
    identity: dict[str, Any],
    png_bytes: bytes | None,
    dom_ax_snapshot: dict[str, Any] | None,
    provenance: dict[str, Any] | None,
    actions: list[dict[str, Any]],
    timings: dict[str, Any],
    requested_verdict: str = "passed",
    failure_reason: str | None = None,
    bundle_id: str | None = None,
) -> tuple[pathlib.Path, dict[str, Any]]:
    """Atomically write an immutable evidence bundle.

    If `requested_verdict == 'passed'` but required identity, PNG, DOM/AX, or provenance
    are missing/invalid, raises ValueError (strict gate: incomplete/disconnected bundles
    can NEVER be marked passed).
    """
    bundles_root.mkdir(parents=True, exist_ok=True)
    bid = bundle_id or f"ev_{int(time.time())}_{secrets.token_hex(4)}"
    final_dir = bundles_root / bid
    if final_dir.exists():
        raise FileExistsError(f"Immutable bundle already exists: {final_dir}")

    id_errors = _validate_identity(identity)
    missing_parts: list[str] = []
    if not png_bytes or not png_bytes.startswith(PNG_MAGIC):
        missing_parts.append("frame.png")
    if dom_ax_snapshot is None:
        missing_parts.append("dom_ax.json")
    if provenance is None:
        missing_parts.append("provenance.json")

    if requested_verdict == "passed" and (id_errors or missing_parts):
        raise ValueError(
            f"INCOMPLETE_OR_DISCONNECTED_BUNDLE: cannot mark passed (identity_errors={id_errors}, missing={missing_parts})"
        )

    stage_dir = bundles_root / f".tmp_{bid}_{secrets.token_hex(4)}"
    stage_dir.mkdir(parents=True, exist_ok=False)
    try:
        checksums: dict[str, str] = {}
        if png_bytes and png_bytes.startswith(PNG_MAGIC):
            (stage_dir / "frame.png").write_bytes(png_bytes)
            checksums["frame.png"] = _sha256_bytes(png_bytes)

        if dom_ax_snapshot is not None:
            raw_dom = (json.dumps(dom_ax_snapshot, indent=2, sort_keys=True) + "\n").encode("utf-8")
            (stage_dir / "dom_ax.json").write_bytes(raw_dom)
            checksums["dom_ax.json"] = _sha256_bytes(raw_dom)

        if provenance is not None:
            raw_prov = (json.dumps(provenance, indent=2, sort_keys=True) + "\n").encode("utf-8")
            (stage_dir / "provenance.json").write_bytes(raw_prov)
            checksums["provenance.json"] = _sha256_bytes(raw_prov)

        raw_timings = (json.dumps(timings, indent=2, sort_keys=True) + "\n").encode("utf-8")
        (stage_dir / "timings.json").write_bytes(raw_timings)
        checksums["timings.json"] = _sha256_bytes(raw_timings)

        manifest: dict[str, Any] = {
            "schema": "kova.ui.evidence_bundle.v1",
            "bundle_id": bid,
            "created_at_ns": time.time_ns(),
            "verdict": requested_verdict,
            "failure_reason": failure_reason,
            "identity": dict(identity),
            "actions": list(actions),
            "checksums": checksums,
            "integrity_errors": id_errors + [f"missing:{m}" for m in missing_parts],
        }
        raw_manifest = (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8")
        (stage_dir / "bundle.json").write_bytes(raw_manifest)

        # Atomic directory publish
        os.replace(stage_dir, final_dir)
    except Exception:
        shutil.rmtree(stage_dir, ignore_errors=True)
        raise

    return final_dir, manifest


def verify_evidence_bundle(bundle_dir: pathlib.Path) -> dict[str, Any]:
    """Verify SHA-256 integrity, version binding, and required artifacts of a bundle."""
    manifest_path = bundle_dir / "bundle.json"
    if not manifest_path.exists():
        return {"valid": False, "errors": ["missing:bundle.json"]}

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    errors: list[str] = []
    errors.extend(_validate_identity(manifest.get("identity", {})))

    checksums: dict[str, str] = manifest.get("checksums", {})
    for fname, expected_sha in checksums.items():
        fpath = bundle_dir / fname
        if not fpath.exists():
            errors.append(f"missing_artifact:{fname}")
            continue
        actual_sha = _sha256_bytes(fpath.read_bytes())
        if actual_sha != expected_sha:
            errors.append(f"sha256_mismatch:{fname}")

    if manifest.get("verdict") == "passed":
        for req in ("frame.png", "dom_ax.json", "provenance.json", "timings.json"):
            if req not in checksums or not (bundle_dir / req).exists():
                errors.append(f"passed_missing_required:{req}")

    return {
        "valid": len(errors) == 0,
        "bundle_id": manifest.get("bundle_id"),
        "verdict": manifest.get("verdict"),
        "errors": errors,
        "manifest": manifest,
    }


def index_failure_points(bundles_root: pathlib.Path) -> list[dict[str, Any]]:
    """Scan a bundles directory and return an indexed list of failed or corrupted bundles."""
    failures: list[dict[str, Any]] = []
    if not bundles_root.exists():
        return failures
    for entry in sorted(bundles_root.iterdir()):
        if not entry.is_dir() or entry.name.startswith("."):
            continue
        v = verify_evidence_bundle(entry)
        manifest = v.get("manifest", {})
        if not v["valid"] or manifest.get("verdict") != "passed":
            actions = manifest.get("actions", [])
            last_action = actions[-1] if actions else None
            failures.append(
                {
                    "bundle_id": entry.name,
                    "bundle_dir": str(entry),
                    "verdict": manifest.get("verdict", "corrupted"),
                    "failure_reason": manifest.get("failure_reason"),
                    "integrity_errors": v["errors"],
                    "build_identity": manifest.get("identity", {}).get("build_identity"),
                    "frame_id": manifest.get("identity", {}).get("frame_id"),
                    "last_action": last_action,
                }
            )
    return failures


def diff_evidence_bundles(dir_a: pathlib.Path, dir_b: pathlib.Path) -> dict[str, Any]:
    """Compute visual (pixel-diff bbox + changed pixel ratio) and semantic (DOM/AX) diff."""
    va = verify_evidence_bundle(dir_a)
    vb = verify_evidence_bundle(dir_b)
    if not va["valid"] or not vb["valid"]:
        raise ValueError(f"Cannot diff invalid bundles: a={va['errors']} b={vb['errors']}")

    # Visual diff
    img_a = Image.open(io.BytesIO((dir_a / "frame.png").read_bytes())).convert("RGB")
    img_b = Image.open(io.BytesIO((dir_b / "frame.png").read_bytes())).convert("RGB")
    size_changed = img_a.size != img_b.size
    if size_changed:
        img_b = img_b.resize(img_a.size)
    w, h = img_a.size
    ba = img_a.tobytes()
    bb = img_b.tobytes()
    min_x, min_y, max_x, max_y = w, h, -1, -1
    changed_px = 0
    for y in range(h):
        row_off = y * w * 3
        for x in range(w):
            off = row_off + x * 3
            if ba[off] != bb[off] or ba[off + 1] != bb[off + 1] or ba[off + 2] != bb[off + 2]:
                changed_px += 1
                if x < min_x:
                    min_x = x
                if y < min_y:
                    min_y = y
                if x > max_x:
                    max_x = x
                if y > max_y:
                    max_y = y
    diff_bbox = None if max_x < 0 else {"x": min_x, "y": min_y, "w": max_x - min_x + 1, "h": max_y - min_y + 1}

    # Semantic DOM/AX diff
    dom_a = json.loads((dir_a / "dom_ax.json").read_text(encoding="utf-8"))
    dom_b = json.loads((dir_b / "dom_ax.json").read_text(encoding="utf-8"))
    nodes_a = {str(n.get("node_id") or n.get("backendNodeId")): n for n in dom_a.get("nodes", [])}
    nodes_b = {str(n.get("node_id") or n.get("backendNodeId")): n for n in dom_b.get("nodes", [])}
    added = sorted(set(nodes_b) - set(nodes_a))
    removed = sorted(set(nodes_a) - set(nodes_b))
    changed = sorted(k for k in (set(nodes_a) & set(nodes_b)) if nodes_a[k] != nodes_b[k])

    return {
        "bundle_a": va["bundle_id"],
        "bundle_b": vb["bundle_id"],
        "visual": {
            "size_changed": size_changed,
            "changed_pixels": changed_px,
            "changed_pixel_ratio": round(changed_px / max(1, w * h), 6),
            "diff_bbox": diff_bbox,
        },
        "semantic": {
            "added_nodes": added,
            "removed_nodes": removed,
            "changed_nodes": changed,
        },
    }

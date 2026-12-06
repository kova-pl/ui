#!/usr/bin/env python3
"""KOV-628 (UI W5) verification suite:
  1. Atomic immutable evidence bundle creation & SHA-256 verification
  2. Strict gate: incomplete or version-disconnected bundles CANNOT be marked 'passed'
  3. Tamper detection: modifying frame.png after write fails verify_evidence_bundle
  4. Failure-point indexing across mixed passed/failed/corrupted bundles
  5. Visual (pixel-diff bbox/ratio) + semantic (DOM/AX) diff between two valid bundles
"""

from __future__ import annotations

import io
import json
import pathlib
import sys
import tempfile

from PIL import Image

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))

from tools.ui_dev_session.evidence_bundle import (  # noqa: E402
    diff_evidence_bundles,
    index_failure_points,
    verify_evidence_bundle,
    write_evidence_bundle,
)


def _make_png(color: tuple[int, int, int], box: tuple[int, int, int, int] | None = None) -> bytes:
    img = Image.new("RGB", (80, 60), color)
    if box is not None:
        for y in range(box[1], box[3]):
            for x in range(box[0], box[2]):
                img.putpixel((x, y), (255, 255, 255))
    buf = io.BytesIO()
    img.save(buf, format="PNG")
    return buf.getvalue()


def run_tests() -> None:
    checks = 0
    with tempfile.TemporaryDirectory(prefix="kova-ui-w5-") as tmp:
        root = pathlib.Path(tmp) / "bundles"
        base_id = {
            "worktree_id": "wt_alpha",
            "application_run_id": "run_01",
            "source_revision": "abc1234",
            "build_identity": "bld_001",
            "code_epoch": 1,
            "target_id": "tgt_main",
            "frame_id": 1,
        }

        # 1. Valid bundle A
        dir_a, man_a = write_evidence_bundle(
            root,
            identity=base_id,
            png_bytes=_make_png((20, 40, 80)),
            dom_ax_snapshot={"nodes": [{"node_id": "btn_1", "role": "button", "label": "Submit"}]},
            provenance={"btn_1": {"file": "app.kova", "line": 42}},
            actions=[{"type": "wait_for_build", "build_identity": "bld_001"}],
            timings={"e2e_ms": 27.4},
            requested_verdict="passed",
            bundle_id="bundle_a",
        )
        va = verify_evidence_bundle(dir_a)
        assert va["valid"] is True and man_a["verdict"] == "passed"
        checks += 2

        # 2. Strict gate: missing PNG or missing build_identity MUST be rejected for 'passed'
        rejected_missing_png = False
        try:
            write_evidence_bundle(
                root,
                identity=base_id,
                png_bytes=None,
                dom_ax_snapshot={"nodes": []},
                provenance={},
                actions=[],
                timings={},
                requested_verdict="passed",
                bundle_id="bad_no_png",
            )
        except ValueError as exc:
            rejected_missing_png = "INCOMPLETE_OR_DISCONNECTED_BUNDLE" in str(exc)
        assert rejected_missing_png
        checks += 1

        disconnected_id = dict(base_id, build_identity="")
        rejected_disconnected = False
        try:
            write_evidence_bundle(
                root,
                identity=disconnected_id,
                png_bytes=_make_png((10, 10, 10)),
                dom_ax_snapshot={"nodes": []},
                provenance={},
                actions=[],
                timings={},
                requested_verdict="passed",
                bundle_id="bad_disconnected",
            )
        except ValueError as exc:
            rejected_disconnected = "missing_identity_field:build_identity" in str(exc)
        assert rejected_disconnected
        checks += 1

        # 3. Valid bundle B with visual + semantic change
        id_b = dict(base_id, build_identity="bld_002", code_epoch=2, frame_id=2)
        dir_b, _ = write_evidence_bundle(
            root,
            identity=id_b,
            png_bytes=_make_png((20, 40, 80), box=(10, 10, 30, 25)),
            dom_ax_snapshot={
                "nodes": [
                    {"node_id": "btn_1", "role": "button", "label": "Saved"},
                    {"node_id": "toast_1", "role": "status", "label": "OK"},
                ]
            },
            provenance={"btn_1": {"file": "app.kova", "line": 42}, "toast_1": {"file": "app.kova", "line": 58}},
            actions=[{"type": "click", "target": "btn_1"}],
            timings={"e2e_ms": 25.1},
            requested_verdict="passed",
            bundle_id="bundle_b",
        )
        diff = diff_evidence_bundles(dir_a, dir_b)
        assert diff["visual"]["diff_bbox"] == {"x": 10, "y": 10, "w": 20, "h": 15}
        assert diff["visual"]["changed_pixels"] == 300
        assert diff["semantic"]["added_nodes"] == ["toast_1"]
        assert diff["semantic"]["changed_nodes"] == ["btn_1"]
        checks += 4

        # 4. Failed bundle + tamper detection + failure-point index
        dir_fail, _ = write_evidence_bundle(
            root,
            identity=dict(id_b, frame_id=3),
            png_bytes=None,
            dom_ax_snapshot={"nodes": []},
            provenance={},
            actions=[{"type": "click", "target": "missing_btn"}],
            timings={"e2e_ms": 5.0},
            requested_verdict="failed",
            failure_reason="assertion_failed: missing_btn not found",
            bundle_id="bundle_fail",
        )
        assert verify_evidence_bundle(dir_fail)["valid"] is True
        # Tamper with a copy of bundle_a
        tamper_dir, _ = write_evidence_bundle(
            root,
            identity=dict(id_b, frame_id=4),
            png_bytes=_make_png((1, 2, 3)),
            dom_ax_snapshot={"nodes": []},
            provenance={},
            actions=[],
            timings={},
            requested_verdict="passed",
            bundle_id="bundle_tampered",
        )
        (tamper_dir / "frame.png").write_bytes(_make_png((9, 9, 9)))
        vt = verify_evidence_bundle(tamper_dir)
        assert vt["valid"] is False and "sha256_mismatch:frame.png" in vt["errors"]
        checks += 2

        failures = index_failure_points(root)
        fail_ids = {f["bundle_id"] for f in failures}
        assert fail_ids == {"bundle_fail", "bundle_tampered"}
        checks += 1

    print(json.dumps({"status": "ok", "checks": checks}, indent=2))


if __name__ == "__main__":
    run_tests()

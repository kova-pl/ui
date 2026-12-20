#!/usr/bin/env python3
"""KOV-628 (UI W5): Live native host evidence bundle, provenance immutability, anti-false-pass
& visual/semantic fixture diff E2E regression.
"""

from __future__ import annotations

import hashlib
import json
import os
import pathlib
import stat
import struct
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "ui_dev_session"))
import evidence_bundle as eb  # noqa: E402
import launcher  # noqa: E402
from pinned_agent_client import PinnedAgentCdpClient  # noqa: E402
from test_cdp_wire_e2e import RawCdpWebSocketClient, http_json  # noqa: E402


def _wait_manifest(path: pathlib.Path, timeout: float = 5.0) -> dict:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.exists():
            try:
                return json.loads(path.read_text(encoding="utf-8"))
            except Exception:
                pass
        time.sleep(0.02)
    raise TimeoutError(f"manifest not published: {path}")




def _make_solid_png(width: int, height: int, rgba: tuple[int, int, int, int]) -> bytes:
    """Builds a minimal valid 8-bit RGBA PNG for offline unit tests."""
    def _chunk(ctype: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
        return struct.pack("!I", len(data)) + ctype + data + struct.pack("!I", crc)

    ihdr = struct.pack("!IIBBBBB", width, height, 8, 6, 0, 0, 0)
    row = b"\x00" + bytes(rgba) * width
    idat = zlib.compress(row * height)
    return (
        b"\x89PNG\r\n\x1a\n"
        + _chunk(b"IHDR", ihdr)
        + _chunk(b"IDAT", idat)
        + _chunk(b"IEND", b"")
    )


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _write_forged_manifest(bundle_dir: pathlib.Path, manifest: dict) -> None:
    bundle_dir.mkdir(parents=True, exist_ok=True)
    (bundle_dir / "bundle-manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True) + "\n",
        encoding="utf-8",
    )


def _base_manifest(bundle_id: str, *, passed: bool = True, verdict: str = "passed") -> dict:
    return {
        "schema": eb.EVIDENCE_SCHEMA,
        "bundle_id": bundle_id,
        "created_at_ns": 1,
        "verdict": verdict,
        "passed": passed,
        "identity": {
            "worktree_id": "wt_unit",
            "worktree_root": "/tmp/wt_unit",
            "application_run_id": "run_unit",
            "source_revision": "rev_unit",
            "build_identity": "bld_unit_1",
            "code_epoch": 1,
            "state_revision": 1,
            "target_id": "tgt_unit",
            "cdp_session_id": "sid_unit",
            "frame_id": 1,
            "fixture_id": "fx_unit",
        },
        "environment": {
            "os_name": "linux",
            "os_release": "6.0",
            "backend": "gtk4",
            "graphics_session": "headless",
            "device_scale_factor": 1.0,
            "client_version": "PinnedAgentCdpClient@1.0.0",
        },
        "completeness": {
            "disconnected": False,
            "interrupted": False,
            "cancelled": False,
            "quota_truncated": False,
            "quota_max_bytes": 1048576,
            "total_bundle_bytes": 0,
            "missing_artifacts": [],
            "truncated_artifacts": [],
        },
        "failure": {"stage": "", "code": "", "message": ""},
        "primary_screenshot": None,
        "preceding_action_count": 0,
        "artifacts": {},
    }


def test_bundle_boundaries_and_comparability() -> None:
    """Offline unit tests for bundle path boundaries, anti-false-pass completeness, and diff safety."""
    with tempfile.TemporaryDirectory(prefix="kova_evidence_unit_") as tmp:
        base = pathlib.Path(tmp)
        ev_root = base / "evidence_store"
        ev_root.mkdir(parents=True)

        outside_secret = base / "outside_secret.txt"
        outside_bytes = b"TOP_SECRET_OUTSIDE_BUNDLE\n"
        outside_secret.write_bytes(outside_bytes)
        outside_meta_matching = {
            "size_bytes": len(outside_bytes),
            "sha256": _sha256_bytes(outside_bytes),
        }
        outside_meta_wrong = {
            "size_bytes": 999999,
            "sha256": "0" * 64,
        }

        png_a = _make_solid_png(4, 4, (20, 40, 60, 255))
        png_b = _make_solid_png(4, 4, (200, 40, 60, 255))
        dom_a = {
            "root": {
                "backendNodeId": 1,
                "nodeName": "BUTTON",
                "nodeValue": "v1",
                "attributes": ["data-kova-instance-id", "inst_1", "data-kova-role", "button"],
                "children": [],
            }
        }
        dom_b = {
            "root": {
                "backendNodeId": 1,
                "nodeName": "BUTTON",
                "nodeValue": "v2",
                "attributes": ["data-kova-instance-id", "inst_1", "data-kova-role", "button"],
                "children": [],
            }
        }
        ax_tree = {"nodes": []}
        env = eb.EnvironmentFingerprint.capture_current(backend="gtk4")
        ident_a = eb.EvidenceIdentity(
            worktree_id="wt_u",
            worktree_root=str(base),
            application_run_id="run_u",
            source_revision="rev_1",
            build_identity="bld_1",
            code_epoch=1,
            state_revision=1,
            target_id="t1",
            cdp_session_id="s1",
            frame_id=1,
            fixture_id="fx_unit",
        )
        ident_b = eb.EvidenceIdentity(
            worktree_id="wt_u",
            worktree_root=str(base),
            application_run_id="run_u",
            source_revision="rev_2",
            build_identity="bld_2",
            code_epoch=2,
            state_revision=2,
            target_id="t1",
            cdp_session_id="s1",
            frame_id=2,
            fixture_id="fx_unit",
        )

        # 1. Baseline passing bundles are valid, passed, and comparable
        eb.save_evidence_bundle(
            ev_root,
            bundle_id="pass_a",
            identity=ident_a,
            environment=env,
            screenshot_png=png_a,
            dom_tree=dom_a,
            ax_tree=ax_tree,
            provenance=[],
            preceding_actions=[],
            stage_latencies=[],
            assertion_passed=True,
        )
        eb.save_evidence_bundle(
            ev_root,
            bundle_id="pass_b",
            identity=ident_b,
            environment=env,
            screenshot_png=png_b,
            dom_tree=dom_b,
            ax_tree=ax_tree,
            provenance=[],
            preceding_actions=[],
            stage_latencies=[],
            assertion_passed=True,
        )
        ok_diff = eb.diff_evidence_bundles(ev_root / "pass_a", ev_root / "pass_b")
        assert ok_diff["comparable"] is True
        assert ok_diff["visual"]["changed_pixels"] == 16

        # 2. Empty artifacts fake-pass manifest MUST be rejected
        empty_pass_dir = ev_root / "fake_empty_artifacts_pass"
        _write_forged_manifest(empty_pass_dir, _base_manifest("fake_empty_artifacts_pass"))
        res_empty = eb.verify_and_load_evidence_bundle(empty_pass_dir)
        assert res_empty["valid"] is False and res_empty["passed"] is False
        assert "empty_artifacts_on_passed_bundle" in res_empty["errors"]
        assert "missing_primary_screenshot_on_passed_bundle" in res_empty["errors"]
        assert (
            "missing_required_artifact_on_passed_bundle:trees/dom_ax_snapshot.json"
            in res_empty["errors"]
        )
        diff_empty = eb.diff_evidence_bundles(ev_root / "pass_a", empty_pass_dir)
        assert diff_empty["comparable"] is False

        # 3. Passed bundle with screenshot but missing trees/dom_ax_snapshot.json MUST be rejected
        no_trees_dir = ev_root / "fake_pass_no_trees"
        (no_trees_dir / "screenshots").mkdir(parents=True)
        (no_trees_dir / "screenshots" / "frame_1.png").write_bytes(png_a)
        man_no_trees = _base_manifest("fake_pass_no_trees")
        man_no_trees["primary_screenshot"] = "screenshots/frame_1.png"
        man_no_trees["artifacts"] = {
            "screenshots/frame_1.png": {
                "size_bytes": len(png_a),
                "sha256": _sha256_bytes(png_a),
            }
        }
        _write_forged_manifest(no_trees_dir, man_no_trees)
        res_no_trees = eb.verify_and_load_evidence_bundle(no_trees_dir)
        assert res_no_trees["valid"] is False and res_no_trees["passed"] is False
        assert (
            "missing_required_artifact_on_passed_bundle:trees/dom_ax_snapshot.json"
            in res_no_trees["errors"]
        )
        assert eb.diff_evidence_bundles(ev_root / "pass_a", no_trees_dir)["comparable"] is False

        # 4. Passed bundle with trees but missing primary_screenshot MUST be rejected
        no_shot_dir = ev_root / "fake_pass_no_screenshot"
        (no_shot_dir / "trees").mkdir(parents=True)
        trees_bytes = json.dumps({"dom": dom_a, "ax": ax_tree}).encode("utf-8")
        (no_shot_dir / "trees" / "dom_ax_snapshot.json").write_bytes(trees_bytes)
        man_no_shot = _base_manifest("fake_pass_no_screenshot")
        man_no_shot["primary_screenshot"] = None
        man_no_shot["artifacts"] = {
            "trees/dom_ax_snapshot.json": {
                "size_bytes": len(trees_bytes),
                "sha256": _sha256_bytes(trees_bytes),
            }
        }
        _write_forged_manifest(no_shot_dir, man_no_shot)
        res_no_shot = eb.verify_and_load_evidence_bundle(no_shot_dir)
        assert res_no_shot["valid"] is False and res_no_shot["passed"] is False
        assert "missing_primary_screenshot_on_passed_bundle" in res_no_shot["errors"]
        assert eb.diff_evidence_bundles(ev_root / "pass_a", no_shot_dir)["comparable"] is False

        # 5. Passed bundle with 0-byte screenshot MUST be rejected
        zero_shot_dir = ev_root / "fake_pass_zero_screenshot"
        (zero_shot_dir / "screenshots").mkdir(parents=True)
        (zero_shot_dir / "trees").mkdir(parents=True)
        (zero_shot_dir / "screenshots" / "frame_1.png").write_bytes(b"")
        (zero_shot_dir / "trees" / "dom_ax_snapshot.json").write_bytes(trees_bytes)
        man_zero = _base_manifest("fake_pass_zero_screenshot")
        man_zero["primary_screenshot"] = "screenshots/frame_1.png"
        man_zero["artifacts"] = {
            "screenshots/frame_1.png": {"size_bytes": 0, "sha256": _sha256_bytes(b"")},
            "trees/dom_ax_snapshot.json": {
                "size_bytes": len(trees_bytes),
                "sha256": _sha256_bytes(trees_bytes),
            },
        }
        _write_forged_manifest(zero_shot_dir, man_zero)
        res_zero = eb.verify_and_load_evidence_bundle(zero_shot_dir)
        assert res_zero["valid"] is False and res_zero["passed"] is False
        assert any("empty_primary_screenshot_on_passed_bundle" in e for e in res_zero["errors"])
        assert eb.diff_evidence_bundles(ev_root / "pass_a", zero_shot_dir)["comparable"] is False

        # 6. External path manifest tests (absolute path, path traversal, symlink escape)
        #    Even with exact matching SHA-256, external paths MUST be rejected;
        #    with wrong SHA-256, validator MUST NOT read the external file (no sha256_mismatch/size_mismatch).
        abs_dir = ev_root / "external_abs_path"
        man_abs = _base_manifest("external_abs_path", passed=False, verdict="failed_assertion")
        man_abs["artifacts"] = {str(outside_secret): outside_meta_wrong}
        _write_forged_manifest(abs_dir, man_abs)
        res_abs = eb.verify_and_load_evidence_bundle(abs_dir)
        assert res_abs["valid"] is False and res_abs["passed"] is False
        assert any(e.startswith("absolute_artifact_path:") for e in res_abs["errors"])
        assert not any(
            e.startswith(("sha256_mismatch:", "size_mismatch:")) for e in res_abs["errors"]
        )

        trav_dir = ev_root / "external_traversal_path"
        man_trav = _base_manifest("external_traversal_path", passed=False, verdict="failed_assertion")
        man_trav["artifacts"] = {
            "../../outside_secret.txt": outside_meta_matching,
            "trees/../../../outside_secret.txt": outside_meta_wrong,
        }
        _write_forged_manifest(trav_dir, man_trav)
        res_trav = eb.verify_and_load_evidence_bundle(trav_dir)
        assert res_trav["valid"] is False and res_trav["passed"] is False
        assert sum(1 for e in res_trav["errors"] if e.startswith("path_traversal_artifact_path:")) == 2
        assert not any(
            e.startswith(("sha256_mismatch:", "size_mismatch:")) for e in res_trav["errors"]
        )

        # Symlink escape in artifacts + provenance
        sym_dir = ev_root / "external_symlink_escape"
        (sym_dir / "screenshots").mkdir(parents=True)
        (sym_dir / "provenance").mkdir(parents=True)
        try:
            os.symlink(outside_secret, sym_dir / "screenshots" / "escape.png")
            os.symlink(outside_secret, sym_dir / "provenance" / "frozen_n4_provenance.json")
            symlink_supported = True
        except OSError:
            symlink_supported = False
        if symlink_supported:
            man_sym = _base_manifest("external_symlink_escape", passed=False, verdict="failed_assertion")
            man_sym["primary_screenshot"] = "screenshots/escape.png"
            man_sym["artifacts"] = {"screenshots/escape.png": outside_meta_wrong}
            _write_forged_manifest(sym_dir, man_sym)
            res_sym = eb.verify_and_load_evidence_bundle(sym_dir)
            assert res_sym["valid"] is False and res_sym["passed"] is False
            assert any(e.startswith("artifact_path_outside_bundle:") for e in res_sym["errors"])
            assert any(e.startswith("unsafe_provenance_path:") for e in res_sym["errors"])
            assert res_sym["frozen_provenance"] == []
            assert not any(
                e.startswith(("sha256_mismatch:", "size_mismatch:")) for e in res_sym["errors"]
            )

        # External primary_screenshot path in manifest
        ext_shot_dir = ev_root / "external_primary_screenshot"
        man_ext_shot = _base_manifest("external_primary_screenshot", passed=False, verdict="failed_assertion")
        man_ext_shot["primary_screenshot"] = "../../outside_secret.txt"
        _write_forged_manifest(ext_shot_dir, man_ext_shot)
        res_ext_shot = eb.verify_and_load_evidence_bundle(ext_shot_dir)
        assert res_ext_shot["valid"] is False and res_ext_shot["passed"] is False
        assert any(e.startswith("unsafe_primary_screenshot:") for e in res_ext_shot["errors"])

        # 7. diff_evidence_bundles MUST return comparable=False (never TypeError) on failed/incomplete bundles
        eb.save_evidence_bundle(
            ev_root,
            bundle_id="fail_missing_png",
            identity=ident_b,
            environment=env,
            screenshot_png=None,
            dom_tree=dom_b,
            ax_tree=ax_tree,
            provenance=[],
            preceding_actions=[],
            stage_latencies=[],
            assertion_passed=True,
        )
        eb.save_evidence_bundle(
            ev_root,
            bundle_id="fail_disconnected",
            identity=ident_b,
            environment=env,
            screenshot_png=png_b,
            dom_tree=dom_b,
            ax_tree=ax_tree,
            provenance=[],
            preceding_actions=[],
            stage_latencies=[],
            assertion_passed=True,
            disconnected=True,
        )
        eb.save_evidence_bundle(
            ev_root,
            bundle_id="fail_assertion",
            identity=ident_b,
            environment=env,
            screenshot_png=png_b,
            dom_tree=dom_b,
            ax_tree=ax_tree,
            provenance=[],
            preceding_actions=[],
            stage_latencies=[],
            assertion_passed=False,
        )
        eb.save_evidence_bundle(
            ev_root,
            bundle_id="fail_quota",
            identity=ident_b,
            environment=env,
            screenshot_png=png_b,
            dom_tree=dom_b,
            ax_tree=ax_tree,
            provenance=[],
            preceding_actions=[],
            stage_latencies=[],
            assertion_passed=True,
            quota_max_bytes=32,
        )

        for failed_id in ("fail_missing_png", "fail_disconnected", "fail_assertion", "fail_quota"):
            d_right = eb.diff_evidence_bundles(ev_root / "pass_a", ev_root / failed_id)
            assert d_right["comparable"] is False, f"expected comparable=False for {failed_id}"
            assert d_right["reason"] == "non_passing_bundle"
            d_left = eb.diff_evidence_bundles(ev_root / failed_id, ev_root / "pass_a")
            assert d_left["comparable"] is False, f"expected comparable=False for {failed_id}"
            assert d_left["reason"] == "non_passing_bundle"

        # 8. No-IHDR PNG, 0x0 PNG, and non-PNG screenshot MUST be rejected (never pass or enter visual diff)
        def _png_chunk(ctype: bytes, data: bytes) -> bytes:
            crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
            return struct.pack("!I", len(data)) + ctype + data + struct.pack("!I", crc)

        no_ihdr_png = (
            b"\x89PNG\r\n\x1a\n"
            + _png_chunk(b"IDAT", zlib.compress(b""))
            + _png_chunk(b"IEND", b"")
        )
        zero_dim_png = (
            b"\x89PNG\r\n\x1a\n"
            + _png_chunk(b"IHDR", struct.pack("!IIBBBBB", 0, 0, 8, 6, 0, 0, 0))
            + _png_chunk(b"IDAT", zlib.compress(b""))
            + _png_chunk(b"IEND", b"")
        )
        for bad_png in (no_ihdr_png, zero_dim_png, b"NOT_A_PNG_AT_ALL"):
            try:
                eb.decode_png_rgba(bad_png)
                raise AssertionError("decode_png_rgba must reject invalid/empty PNG")
            except ValueError:
                pass

        for bad_id, bad_png in (
            ("save_no_ihdr_png", no_ihdr_png),
            ("save_zero_dim_png", zero_dim_png),
        ):
            saved_bad = eb.save_evidence_bundle(
                ev_root,
                bundle_id=bad_id,
                identity=ident_b,
                environment=env,
                screenshot_png=bad_png,
                dom_tree=dom_b,
                ax_tree=ax_tree,
                provenance=[],
                preceding_actions=[],
                stage_latencies=[],
                assertion_passed=True,
            )
            assert saved_bad["passed"] is False
            assert saved_bad["verdict"] == "failed_missing_artifact"
            assert eb.diff_evidence_bundles(ev_root / "pass_a", ev_root / bad_id)["comparable"] is False

        for forged_id, forged_png in (
            ("forged_no_ihdr_png", no_ihdr_png),
            ("forged_zero_dim_png", zero_dim_png),
            ("forged_non_png_bytes", b"NOT_A_PNG_PAYLOAD"),
        ):
            fdir = ev_root / forged_id
            (fdir / "screenshots").mkdir(parents=True)
            (fdir / "trees").mkdir(parents=True)
            (fdir / "screenshots" / "frame_1.png").write_bytes(forged_png)
            (fdir / "trees" / "dom_ax_snapshot.json").write_bytes(trees_bytes)
            fman = _base_manifest(forged_id)
            fman["primary_screenshot"] = "screenshots/frame_1.png"
            fman["artifacts"] = {
                "screenshots/frame_1.png": {
                    "size_bytes": len(forged_png),
                    "sha256": _sha256_bytes(forged_png),
                },
                "trees/dom_ax_snapshot.json": {
                    "size_bytes": len(trees_bytes),
                    "sha256": _sha256_bytes(trees_bytes),
                },
            }
            _write_forged_manifest(fdir, fman)
            fres = eb.verify_and_load_evidence_bundle(fdir)
            assert fres["valid"] is False and fres["passed"] is False
            assert any("invalid_primary_screenshot_on_passed_bundle" in e for e in fres["errors"])
            assert eb.diff_evidence_bundles(ev_root / "pass_a", fdir)["comparable"] is False

        # 9. 0-byte or corrupt trees/dom_ax_snapshot.json MUST be rejected on passed bundles
        for trees_case_id, bad_trees_bytes, err_prefix in (
            ("forged_zero_trees", b"", "empty_required_artifact_on_passed_bundle"),
            ("forged_corrupt_trees_json", b"{not valid json", "invalid_required_artifact_on_passed_bundle"),
            (
                "forged_missing_ax_trees",
                json.dumps({"dom": dom_a, "ax": "not_a_dict"}).encode("utf-8"),
                "invalid_required_artifact_on_passed_bundle",
            ),
        ):
            tdir = ev_root / trees_case_id
            (tdir / "screenshots").mkdir(parents=True)
            (tdir / "trees").mkdir(parents=True)
            (tdir / "screenshots" / "frame_1.png").write_bytes(png_a)
            (tdir / "trees" / "dom_ax_snapshot.json").write_bytes(bad_trees_bytes)
            tman = _base_manifest(trees_case_id)
            tman["primary_screenshot"] = "screenshots/frame_1.png"
            tman["artifacts"] = {
                "screenshots/frame_1.png": {
                    "size_bytes": len(png_a),
                    "sha256": _sha256_bytes(png_a),
                },
                "trees/dom_ax_snapshot.json": {
                    "size_bytes": len(bad_trees_bytes),
                    "sha256": _sha256_bytes(bad_trees_bytes),
                },
            }
            _write_forged_manifest(tdir, tman)
            tres = eb.verify_and_load_evidence_bundle(tdir)
            assert tres["valid"] is False and tres["passed"] is False
            assert any(err_prefix in e for e in tres["errors"])
            assert eb.diff_evidence_bundles(ev_root / "pass_a", tdir)["comparable"] is False

        # 10. Undeclared provenance/frozen_n4_provenance.json MUST be rejected and never loaded
        undecl_prov_dir = ev_root / "undeclared_provenance"
        (undecl_prov_dir / "screenshots").mkdir(parents=True)
        (undecl_prov_dir / "trees").mkdir(parents=True)
        (undecl_prov_dir / "provenance").mkdir(parents=True)
        (undecl_prov_dir / "screenshots" / "frame_1.png").write_bytes(png_a)
        (undecl_prov_dir / "trees" / "dom_ax_snapshot.json").write_bytes(trees_bytes)
        (undecl_prov_dir / "provenance" / "frozen_n4_provenance.json").write_text(
            json.dumps([{"instance_id": "inst_1", "file": "forged.kova", "line": 999}]) + "\n",
            encoding="utf-8",
        )
        man_undecl_prov = _base_manifest("undeclared_provenance")
        man_undecl_prov["primary_screenshot"] = "screenshots/frame_1.png"
        man_undecl_prov["artifacts"] = {
            "screenshots/frame_1.png": {
                "size_bytes": len(png_a),
                "sha256": _sha256_bytes(png_a),
            },
            "trees/dom_ax_snapshot.json": {
                "size_bytes": len(trees_bytes),
                "sha256": _sha256_bytes(trees_bytes),
            },
        }
        _write_forged_manifest(undecl_prov_dir, man_undecl_prov)
        res_undecl_prov = eb.verify_and_load_evidence_bundle(undecl_prov_dir)
        assert res_undecl_prov["valid"] is False and res_undecl_prov["passed"] is False
        assert "undeclared_provenance_artifact" in res_undecl_prov["errors"]
        assert res_undecl_prov["frozen_provenance"] == []
        assert eb.diff_evidence_bundles(ev_root / "pass_a", undecl_prov_dir)["comparable"] is False

        # 11. Malformed/heterogeneous DOM snapshots in diff_evidence_bundles MUST never raise TypeError/AttributeError
        eb.save_evidence_bundle(
            ev_root,
            bundle_id="pass_str_dom_root",
            identity=ident_b,
            environment=env,
            screenshot_png=png_b,
            dom_tree={"root": "test_ui_case_name", "nodes": []},
            ax_tree=ax_tree,
            provenance=[],
            preceding_actions=[],
            stage_latencies=[],
            assertion_passed=True,
        )
        res_str_root = eb.verify_and_load_evidence_bundle(ev_root / "pass_str_dom_root")
        assert res_str_root["valid"] is True and res_str_root["passed"] is True
        diff_str_root = eb.diff_evidence_bundles(ev_root / "pass_a", ev_root / "pass_str_dom_root")
        assert diff_str_root["comparable"] is False
        assert diff_str_root["reason"] == "invalid_dom_ax_snapshot"

        eb.save_evidence_bundle(
            ev_root,
            bundle_id="pass_null_backend_id",
            identity=ident_b,
            environment=env,
            screenshot_png=png_b,
            dom_tree={
                "root": {
                    "backendNodeId": None,
                    "nodeName": "DIV",
                    "attributes": [],
                    "children": [
                        {
                            "backendNodeId": 1,
                            "nodeName": "BUTTON",
                            "nodeValue": "v2",
                            "attributes": ["data-kova-instance-id", "inst_1", "data-kova-role", "button"],
                            "children": [],
                        }
                    ],
                }
            },
            ax_tree=ax_tree,
            provenance=[],
            preceding_actions=[],
            stage_latencies=[],
            assertion_passed=True,
        )
        diff_null_bid = eb.diff_evidence_bundles(ev_root / "pass_a", ev_root / "pass_null_backend_id")
        assert diff_null_bid["comparable"] is True

        eb.save_evidence_bundle(
            ev_root,
            bundle_id="pass_bad_dom_attrs",
            identity=ident_b,
            environment=env,
            screenshot_png=png_b,
            dom_tree={
                "root": {
                    "backendNodeId": 1,
                    "nodeName": "BUTTON",
                    "attributes": "not_a_list",
                    "children": [],
                }
            },
            ax_tree=ax_tree,
            provenance=[],
            preceding_actions=[],
            stage_latencies=[],
            assertion_passed=True,
        )
        diff_bad_attrs = eb.diff_evidence_bundles(ev_root / "pass_a", ev_root / "pass_bad_dom_attrs")
        assert diff_bad_attrs["comparable"] is False
        assert diff_bad_attrs["reason"] == "invalid_dom_ax_snapshot"

        # 12. Windows drive-anchored path (C:foo.txt) and symlink loop (ELOOP) MUST be rejected without crashing
        win_drive_dir = ev_root / "external_win_drive_path"
        man_win_drive = _base_manifest(
            "external_win_drive_path", passed=False, verdict="failed_assertion"
        )
        man_win_drive["artifacts"] = {"C:foo.txt": outside_meta_wrong}
        _write_forged_manifest(win_drive_dir, man_win_drive)
        res_win_drive = eb.verify_and_load_evidence_bundle(win_drive_dir)
        assert res_win_drive["valid"] is False and res_win_drive["passed"] is False
        assert "absolute_artifact_path:C:foo.txt" in res_win_drive["errors"]

        if symlink_supported:
            loop_dir = ev_root / "symlink_loop_bundle"
            (loop_dir / "screenshots").mkdir(parents=True)
            os.symlink("loop_b.png", loop_dir / "screenshots" / "loop_a.png")
            os.symlink("loop_a.png", loop_dir / "screenshots" / "loop_b.png")
            man_loop = _base_manifest("symlink_loop_bundle", passed=False, verdict="failed_assertion")
            man_loop["artifacts"] = {"screenshots/loop_a.png": outside_meta_wrong}
            _write_forged_manifest(loop_dir, man_loop)
            res_loop = eb.verify_and_load_evidence_bundle(loop_dir)
            assert res_loop["valid"] is False and res_loop["passed"] is False
            assert "invalid_artifact_path:screenshots/loop_a.png" in res_loop["errors"]


def main() -> int:
    test_bundle_boundaries_and_comparability()
    if len(sys.argv) >= 2 and sys.argv[1] == "--unit-only":
        print("[PASS] kova_evidence_bundle_unit_tests (KOV-628)")
        return 0
    if len(sys.argv) < 2:
        print("usage: test_evidence_bundle.py <kova_ui_dev_host_bin>", file=sys.stderr)
        return 2
    host_bin = pathlib.Path(sys.argv[1]).resolve()
    assert host_bin.exists()

    with tempfile.TemporaryDirectory(prefix="kova_kov628_e2e_") as tmp:
        base = pathlib.Path(tmp)
        wt_dir = base / "worktree"
        (wt_dir / "app").mkdir(parents=True)
        src_file = wt_dir / "app" / "dev_view.kova"
        orig_lines = [f"// line {i}: original_v1_button_spec" for i in range(1, 45)]
        orig_lines[17] = 'Button("IncrementButton", width: 180) // V1_ORIG_SOURCE'
        src_file.write_text("\n".join(orig_lines) + "\n", encoding="utf-8")

        ns = launcher.allocate_run_namespace(base / "state", wt_dir, "KovaEvidenceApp", run_id="run_w5_01")
        ev_root = base / "evidence_store"

        proc = subprocess.Popen(
            [
                str(host_bin),
                "--worktree-id",
                ns.worktree_id,
                "--worktree-root",
                ns.worktree_root,
                "--app-name",
                "KovaEvidenceApp",
                "--run-id",
                ns.application_run_id,
                "--source-revision",
                "rev_w5_v1",
                "--build-identity",
                "bld_w5_v1_0001",
                "--profile-dir",
                str(ns.profile_dir),
                "--manifest-path",
                str(ns.manifest_path),
                "--run-token",
                "tok_w5_0001",
            ],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            man = _wait_manifest(ns.manifest_path)
            port = man["endpoint"]["port"]
            http_base = f"http://127.0.0.1:{port}"
            _, targets = http_json(f"{http_base}/json/list")
            tid = targets[0]["id"]

            ws = RawCdpWebSocketClient(man["endpoint"]["ws_browser_url"])
            sid = ws.call("Target.attachToTarget", {"targetId": tid, "role": "controller"})["result"][
                "sessionId"
            ]
            client = PinnedAgentCdpClient(http_base, ws, sid)
            client.enable_standard_domains()

            # 1. Capture baseline Bundle V1 from live native host
            bar_v1 = ws.call(
                "KovaDev.waitForFrameBarrier", {"mode": "latest"}, session_id=sid
            )["result"]
            png_v1 = client.capture_png()
            dom_v1 = ws.call("DOM.getDocument", {}, session_id=sid)["result"]
            ax_v1 = ws.call("Accessibility.getFullAXTree", {}, session_id=sid)["result"]
            host_backend = str(man.get("host", {}).get("backend", "gtk4"))
            env = eb.EnvironmentFingerprint.capture_current(backend=host_backend)

            ident_v1 = eb.EvidenceIdentity(
                worktree_id=ns.worktree_id,
                worktree_root=ns.worktree_root,
                application_run_id=ns.application_run_id,
                source_revision=bar_v1["source_revision"],
                build_identity=bar_v1["build_identity"],
                code_epoch=int(bar_v1["code_epoch"]),
                state_revision=int(bar_v1["state_revision"]),
                target_id=tid,
                cdp_session_id=sid,
                frame_id=int(bar_v1["frame_id"]),
                fixture_id="fx_counter_main",
            )
            saved_v1 = eb.save_evidence_bundle(
                ev_root,
                bundle_id="bundle_v1_baseline",
                identity=ident_v1,
                environment=env,
                screenshot_png=png_v1,
                dom_tree=dom_v1,
                ax_tree=ax_v1,
                provenance=bar_v1["envelope"]["provenance"],
                preceding_actions=[],
                stage_latencies=[
                    eb.StageLatencyRecord(
                        trace_kind="edit_to_image",
                        step_id="boot_v1",
                        build_identity=ident_v1.build_identity,
                        code_epoch=ident_v1.code_epoch,
                        frame_id=ident_v1.frame_id,
                        status="ok",
                        fallback_strategy="none",
                        compile_ms=4.2,
                        publish_ms=0.5,
                        capture_ms=1.1,
                        total_ms=5.8,
                    )
                ],
                assertion_passed=True,
            )
            assert saved_v1["passed"] is True

            # 2. Mutate workspace source file AFTER saving V1 -> saved V1 provenance MUST NOT change!
            mut_lines = list(orig_lines)
            mut_lines[17] = 'Button("IncrementButton", width: 300) // V2_MUTATED_WORKSPACE'
            src_file.write_text("\n".join(mut_lines) + "\n", encoding="utf-8")

            loaded_v1 = eb.verify_and_load_evidence_bundle(
                ev_root / "bundle_v1_baseline",
                expected_identity={"build_identity": "bld_w5_v1_0001", "target_id": tid},
                expected_environment={"backend": host_backend},
            )
            assert loaded_v1["valid"] is True and loaded_v1["passed"] is True
            btn_prov_v1 = [
                p for p in loaded_v1["frozen_provenance"] if p.get("instance_id") == "inst_btn_increment"
            ][0]
            assert "V1_ORIG_SOURCE" in btn_prov_v1["frozen_snippet"]
            assert "V2_MUTATED_WORKSPACE" not in btn_prov_v1["frozen_snippet"]

            # 3. Perform real click + incremental refresh to V2 and capture Bundle V2 on same fixture
            t0 = time.perf_counter()
            btn_widget = client.locate_widgets(role="button", name="IncrementButton")[0]
            client.click_widget(btn_widget)
            click_ms = (time.perf_counter() - t0) * 1000.0

            t1 = time.perf_counter()
            ref_v2 = ws.call(
                "KovaDev.applyIncrementalRefresh",
                {
                    "sourceRevision": "rev_w5_v2",
                    "buildIdentity": "bld_w5_v2_0002",
                    "editCategory": "style",
                    "prependedBannerText": "V2 EVIDENCE BANNER",
                },
                session_id=sid,
            )["result"]
            edit_ms = (time.perf_counter() - t1) * 1000.0

            png_v2 = client.capture_png()
            dom_v2 = ws.call("DOM.getDocument", {}, session_id=sid)["result"]
            ax_v2 = ws.call("Accessibility.getFullAXTree", {}, session_id=sid)["result"]
            bar_v2 = ref_v2["barrier"]

            ident_v2 = eb.EvidenceIdentity(
                worktree_id=ns.worktree_id,
                worktree_root=ns.worktree_root,
                application_run_id=ns.application_run_id,
                source_revision=bar_v2["sourceRevision"],
                build_identity=bar_v2["buildIdentity"],
                code_epoch=int(bar_v2["codeEpoch"]),
                state_revision=int(bar_v2["stateRevision"]),
                target_id=tid,
                cdp_session_id=sid,
                frame_id=int(bar_v2["frameId"]),
                fixture_id="fx_counter_main",
            )
            eb.save_evidence_bundle(
                ev_root,
                bundle_id="bundle_v2_updated",
                identity=ident_v2,
                environment=env,
                screenshot_png=png_v2,
                dom_tree=dom_v2,
                ax_tree=ax_v2,
                provenance=bar_v2["envelope"]["provenance"],
                preceding_actions=[
                    eb.ActionRecord(
                        seq=1,
                        action_kind="click",
                        selector_or_target="role=button,name=IncrementButton",
                        payload_summary="left_click",
                        outcome="delivered",
                        frame_id_after=ident_v2.frame_id,
                        duration_ms=round(click_ms, 3),
                    )
                ],
                stage_latencies=[
                    eb.StageLatencyRecord(
                        trace_kind="input_to_image",
                        step_id="click_1",
                        build_identity=ident_v1.build_identity,
                        code_epoch=ident_v1.code_epoch,
                        frame_id=ident_v1.frame_id + 1,
                        status="ok",
                        fallback_strategy="none",
                        compile_ms=0.0,
                        publish_ms=0.2,
                        capture_ms=0.9,
                        total_ms=max(0.5, round(click_ms, 3)),
                    ),
                    eb.StageLatencyRecord(
                        trace_kind="edit_to_image",
                        step_id="edit_failed_compile",
                        build_identity="bld_w5_bad",
                        code_epoch=ident_v1.code_epoch,
                        frame_id=ident_v1.frame_id + 1,
                        status="failed",
                        fallback_strategy="none",
                        compile_ms=3.1,
                        publish_ms=0.0,
                        capture_ms=0.0,
                        total_ms=3.1,
                        error_code="COMPILE_FAILED",
                    ),
                    eb.StageLatencyRecord(
                        trace_kind="edit_to_image",
                        step_id="edit_v2_fallback",
                        build_identity=ident_v2.build_identity,
                        code_epoch=ident_v2.code_epoch,
                        frame_id=ident_v2.frame_id,
                        status="fallback",
                        fallback_strategy="clean_reset_rebuild",
                        compile_ms=4.0,
                        publish_ms=0.6,
                        capture_ms=1.2,
                        total_ms=max(1.0, round(edit_ms, 3)),
                    ),
                ],
                assertion_passed=True,
            )

            # 4. Verify independent CSV + JSONL latency summarization (including failures & fallbacks!)
            lat_stats = eb.summarize_stage_latencies(ev_root / "bundle_v2_updated")
            assert lat_stats["edit_to_image"]["total_count"] == 2
            assert lat_stats["edit_to_image"]["failed_count"] == 1
            assert lat_stats["edit_to_image"]["fallback_count"] == 1
            assert lat_stats["input_to_image"]["total_count"] == 1
            assert lat_stats["input_to_image"]["ok_count"] == 1

            # 5. Verify same-fixture visual (RGBA pixel diff bbox) & semantic (DOM/AX) diffing
            diff = eb.diff_evidence_bundles(
                ev_root / "bundle_v1_baseline", ev_root / "bundle_v2_updated"
            )
            assert diff["comparable"] is True
            assert diff["visual"]["changed_pixels"] > 0
            assert diff["visual"]["diff_bounding_box"]["width"] > 0
            added_keys = {n["key"] for n in diff["semantic"]["added_nodes"]}
            mod_keys = {n["key"] for n in diff["semantic"]["modified_nodes"]}
            assert "inst_banner_0" in added_keys
            assert "inst_btn_label_0" in mod_keys

            # 6. Anti-false-pass checks: disconnected, missing artifact, quota-truncated, & mismatched identity
            disc_man = eb.save_evidence_bundle(
                ev_root,
                bundle_id="bundle_v3_disconnected",
                identity=ident_v2,
                environment=env,
                screenshot_png=png_v2,
                dom_tree=dom_v2,
                ax_tree=ax_v2,
                provenance=bar_v2["envelope"]["provenance"],
                preceding_actions=[],
                stage_latencies=[],
                assertion_passed=True,  # Even when caller passes True, disconnected MUST fail!
                disconnected=True,
            )
            assert disc_man["passed"] is False
            assert disc_man["verdict"] == "failed_incomplete_run"

            miss_man = eb.save_evidence_bundle(
                ev_root,
                bundle_id="bundle_v4_missing_png",
                identity=ident_v2,
                environment=env,
                screenshot_png=None,
                dom_tree=dom_v2,
                ax_tree=ax_v2,
                provenance=[],
                preceding_actions=[],
                stage_latencies=[],
                assertion_passed=True,
            )
            assert miss_man["passed"] is False
            assert miss_man["verdict"] == "failed_missing_artifact"

            quota_man = eb.save_evidence_bundle(
                ev_root,
                bundle_id="bundle_v5_quota_truncated",
                identity=ident_v2,
                environment=env,
                screenshot_png=png_v2,
                dom_tree=dom_v2,
                ax_tree=ax_v2,
                provenance=[],
                preceding_actions=[],
                stage_latencies=[],
                assertion_passed=True,
                quota_max_bytes=128,  # Tiny quota triggers explicit truncation failure
            )
            assert quota_man["passed"] is False
            assert quota_man["verdict"] == "failed_quota_truncated"

            # Identity & environment mismatch check on valid bundle_v2_updated MUST fail explicitly
            mismatch_load = eb.verify_and_load_evidence_bundle(
                ev_root / "bundle_v2_updated",
                expected_identity={"build_identity": "bld_wrong_9999"},
            )
            assert mismatch_load["valid"] is False and mismatch_load["passed"] is False
            assert mismatch_load["verdict"] == "failed_identity_or_env_mismatch"

            # Tampering with a file on disk MUST be caught by SHA-256 integrity verifier
            tamper_target = ev_root / "bundle_v3_disconnected" / "env" / "environment.json"
            tamper_target.chmod(stat.S_IWUSR | stat.S_IRUSR)
            tamper_target.write_text('{"tampered": true}\n', encoding="utf-8")
            tampered_load = eb.verify_and_load_evidence_bundle(ev_root / "bundle_v3_disconnected")
            assert tampered_load["valid"] is False
            assert any("sha256_mismatch" in e for e in tampered_load["errors"])

            # Failing or incomplete bundles must never enter visual/semantic diff (and must not raise TypeError)
            for non_pass_id in (
                "bundle_v3_disconnected",
                "bundle_v4_missing_png",
                "bundle_v5_quota_truncated",
            ):
                bad_diff = eb.diff_evidence_bundles(
                    ev_root / "bundle_v1_baseline", ev_root / non_pass_id
                )
                assert bad_diff["comparable"] is False

            # 7. Failure-point indexing must surface all 3 failing bundles (v3, v4, v5)
            fail_idx = eb.index_failure_points(ev_root)
            fail_ids = {f["bundle_id"] for f in fail_idx}
            assert fail_ids == {
                "bundle_v3_disconnected",
                "bundle_v4_missing_png",
                "bundle_v5_quota_truncated",
            }

            ws.close()
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=3.0)

    print("[PASS] kova_evidence_bundle_tests (KOV-628)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

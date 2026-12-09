#!/usr/bin/env python3
"""KOV-606 E2E regression: two-worktree isolation, crash containment, restart invalidation & clean exit."""

from __future__ import annotations

import json
import os
import pathlib
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "contracts" / "cdp-dev-session"))
sys.path.insert(0, str(ROOT / "tools" / "ui_dev_session"))

import launcher  # noqa: E402
import verify as contract_verify  # noqa: E402

_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def http_json(url: str, method: str = "GET") -> tuple[int, dict]:
    req = urllib.request.Request(url, method=method)
    try:
        with _OPENER.open(req, timeout=2.0) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        return exc.code, json.loads(exc.read().decode("utf-8"))


def wait_for_manifest(path: pathlib.Path, timeout_s: float = 5.0) -> dict:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if path.exists():
            try:
                return json.loads(path.read_text(encoding="utf-8"))
            except Exception:
                pass
        time.sleep(0.05)
    raise AssertionError(f"timed out waiting for manifest at {path}")


def spawn_host(
    host_bin: str,
    state_root: pathlib.Path,
    worktree_root: pathlib.Path,
    app_name: str,
    resource_file: pathlib.Path,
    run_id: str,
    source_rev: str,
) -> tuple[subprocess.Popen, launcher.RunNamespace, dict]:
    ns = launcher.allocate_run_namespace(state_root, worktree_root, app_name, run_id=run_id)
    bld = launcher.compute_build_identity(resource_file.read_bytes())
    cmd = [
        host_bin,
        "--worktree-id",
        ns.worktree_id,
        "--worktree-root",
        ns.worktree_root,
        "--app-name",
        app_name,
        "--run-id",
        ns.application_run_id,
        "--source-revision",
        source_rev,
        "--build-identity",
        bld,
        "--resource-file",
        str(resource_file),
        "--profile-dir",
        str(ns.profile_dir),
        "--manifest-path",
        str(ns.manifest_path),
    ]
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    manifest = wait_for_manifest(ns.manifest_path)
    return proc, ns, manifest


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: test_dev_host_e2e.py <path-to-kova_ui_dev_host>", file=sys.stderr)
        return 2
    host_bin = sys.argv[1]

    procs: list[subprocess.Popen] = []
    try:
        with tempfile.TemporaryDirectory(prefix="kova-kov606-e2e-") as td:
            root = pathlib.Path(td)
            state_root = root / "state"
            wt_a = root / "wt_alpha"
            wt_b = root / "wt_beta"
            wt_a.mkdir()
            wt_b.mkdir()
            res_a = wt_a / "app_resource.txt"
            res_b = wt_b / "app_resource.txt"
            res_a.write_text("ALPHA_WORKTREE_ASSET_V1\n", encoding="utf-8")
            res_b.write_text("BETA_WORKTREE_ASSET_V1\n", encoding="utf-8")

            proc_a, ns_a, man_a = spawn_host(
                host_bin, state_root, wt_a, "SameApp", res_a, "run_alpha_gen1_01", "aaaa111"
            )
            procs.append(proc_a)
            proc_b, ns_b, man_b = spawn_host(
                host_bin, state_root, wt_b, "SameApp", res_b, "run_beta_gen1_01", "bbbb222"
            )
            procs.append(proc_b)

            # 1. Both manifests conform strictly to kova.ui.dev_session_manifest.v1 schema.
            for label, man in (("alpha", man_a), ("beta", man_b)):
                errs = contract_verify.validate_manifest(man)
                assert not errs, f"{label} manifest schema violations: {errs}"
                assert man["full_browser_compatible"] is False

            # 2. Disjoint endpoints, profiles, worktree_ids, and KOV-603 launcher ownership verification.
            assert man_a["identity"]["worktree_id"] != man_b["identity"]["worktree_id"]
            assert man_a["endpoint"]["port"] != man_b["endpoint"]["port"]
            assert man_a["process"]["profile_dir"] != man_b["process"]["profile_dir"]
            assert launcher.verify_instance_ownership(man_a) == "live_owned"
            assert launcher.verify_instance_ownership(man_b) == "live_owned"
            discovered = launcher.discover_instances(state_root, require_unique=False)
            assert len(discovered) == 2

            url_a = man_a["endpoint"]["http_discovery_url"]
            url_b = man_b["endpoint"]["http_discovery_url"]

            code, snap_a = http_json(f"{url_a}/snapshot")
            assert code == 200 and snap_a["loaded_resource_label"] == "ALPHA_WORKTREE_ASSET_V1"
            code, snap_b = http_json(f"{url_b}/snapshot")
            assert code == 200 and snap_b["loaded_resource_label"] == "BETA_WORKTREE_ASSET_V1"

            # 3. Conservative capability check + /json/protocol strict schema conformance.
            code, caps_a = http_json(f"{url_a}/capabilities")
            assert code == 200
            assert caps_a["full_browser_compatible"] is False
            assert caps_a["capabilities"]["background_non_intrusive_capture"]["status"] == "unsupported"
            assert caps_a["capabilities"]["background_non_intrusive_input"]["status"] == "unsupported"
            assert caps_a["capabilities"]["no_window_server_hidden_window"]["status"] == "unsupported"

            code, proto_a = http_json(f"{url_a}/json/protocol")
            assert code == 200
            assert set(proto_a.keys()) == {
                "schema",
                "product",
                "full_browser_compatible",
                "unknown_capability_policy",
                "error_codes",
                "domains",
            }
            assert proto_a["schema"] == "kova.ui.cdp_capabilities.v1"
            assert proto_a["full_browser_compatible"] is False
            assert contract_verify.query_capability(proto_a, "Runtime", "Runtime.evaluate") == "unsupported"
            assert contract_verify.query_capability(proto_a, "Page", "Page.unknownMethod") == "unsupported"

            tgt_a1 = man_a["identity"]["targets"][0]["target_id"]
            sess_a1 = man_a["identity"]["targets"][0]["cdp_sessions"][0]["cdp_session_id"]
            code, bg_res = http_json(
                f"{url_a}/dispatch?run_id=run_alpha_gen1_01&target_id={tgt_a1}&session_id={sess_a1}&action=background.capture",
                method="POST",
            )
            assert code == 409 and bg_res["cdp_error_code"] == -32001

            # URL-decoded payload + native retained accessibility tree dispatch check.
            code, set_res = http_json(
                f"{url_a}/dispatch?run_id=run_alpha_gen1_01&target_id={tgt_a1}&session_id={sess_a1}&action=input.set_text&payload=Hello%20Kova%20Host",
                method="POST",
            )
            assert code == 200 and set_res["ok"] is True
            code, snap_a_after = http_json(f"{url_a}/snapshot")
            assert code == 200 and snap_a_after["input_text"] == "Hello Kova Host"
            code, ax_res = http_json(
                f"{url_a}/dispatch?run_id=run_alpha_gen1_01&target_id={tgt_a1}&session_id={sess_a1}&action=accessibility.tree",
                method="POST",
            )
            assert code == 200 and "DevHostRoot" in ax_res["message"]

            # 4. Single-instance crash (SIGKILL) on alpha MUST NOT affect beta.
            proc_a.send_signal(signal.SIGKILL)
            proc_a.wait(timeout=3.0)
            assert proc_b.poll() is None, "beta must remain alive after alpha crash"
            code, health_b = http_json(f"{url_b}/health")
            assert code == 200 and health_b["application_run_id"] == "run_beta_gen1_01"

            # 5. Restart alpha -> new run_id; old run_id & target_id MUST be rejected (-32002).
            proc_a2, ns_a2, man_a2 = spawn_host(
                host_bin, state_root, wt_a, "SameApp", res_a, "run_alpha_gen2_02", "aaaa222"
            )
            procs.append(proc_a2)
            url_a2 = man_a2["endpoint"]["http_discovery_url"]

            code, stale_res = http_json(
                f"{url_a2}/dispatch?run_id=run_alpha_gen1_01&target_id={tgt_a1}&session_id={sess_a1}&action=button.click",
                method="POST",
            )
            assert code == 409 and stale_res["cdp_error_code"] == -32002
            assert stale_res["error_code"] == "STALE_TARGET_OR_SESSION"

            # 6. Graceful shutdown removes manifest and exits 0 with zero orphan processes.
            for proc, ns, url in ((proc_a2, ns_a2, url_a2), (proc_b, ns_b, url_b)):
                code, sd = http_json(f"{url}/shutdown", method="POST")
                assert code == 200 and sd["ok"] is True
                rc = proc.wait(timeout=3.0)
                assert rc == 0, f"expected clean exit 0, got {rc}"
                assert not ns.manifest_path.exists(), "manifest must be cleaned up on graceful exit"

        print("kova_dev_host_e2e_tests: all checks passed")
        return 0
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait(timeout=2.0)


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""KOV-603 (UI W1) Integration & Fault Regression Suite."""

from __future__ import annotations

import json
import os
import pathlib
import shutil
import socket
import sys
import tempfile
import unittest
from unittest import mock
import urllib.request

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT / "contracts/cdp-dev-session"))
sys.path.insert(0, str(REPO_ROOT))

import verify as n1_verify  # type: ignore  # noqa: E402
from tools.ui_dev_session import launcher as launcher_mod  # noqa: E402
from tools.ui_dev_session.launcher import (  # noqa: E402
    AmbiguousInstanceError,
    atomic_write_json,
    compute_build_identity,
    discover_instances,
    get_process_start_time_ns,
    launch_isolated_instance,
    safe_terminate_owned_manifest,
    sanitize_app_name,
    verify_instance_ownership,
)


def _unused_loopback_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def main() -> int:
    checks = 0
    with tempfile.TemporaryDirectory(prefix="kova-ui-w1-test-") as tmp:
        tmp_path = pathlib.Path(tmp)
        state_root = tmp_path / "state"
        wt_a = tmp_path / "wt-alpha"
        wt_b = tmp_path / "wt-beta"
        wt_a.mkdir()
        wt_b.mkdir()

        # Shared immutable build identity (simulating CAS hit across two worktrees)
        shared_build = compute_build_identity(b"same-immutable-cas-artifact-v1")

        inst_a = launch_isolated_instance(
            state_root=state_root,
            worktree_root=wt_a,
            app_name="settings_app",
            source_revision="362c6ca1",
            build_identity=shared_build,
        )
        inst_b = launch_isolated_instance(
            state_root=state_root,
            worktree_root=wt_b,
            app_name="settings_app",
            source_revision="362c6ca1",
            build_identity=shared_build,
        )

        try:
            # 1. Both manifests satisfy KOV-602 contract
            assert n1_verify.validate_manifest(inst_a.manifest) == []
            assert n1_verify.validate_manifest(inst_b.manifest) == []
            checks += 2

            # 2. Same app name across two worktrees -> zero endpoint/profile/data crosstalk
            assert inst_a.namespace.worktree_id != inst_b.namespace.worktree_id
            assert inst_a.namespace.application_run_id != inst_b.namespace.application_run_id
            assert inst_a.manifest["endpoint"]["port"] != inst_b.manifest["endpoint"]["port"]
            assert inst_a.namespace.profile_dir != inst_b.namespace.profile_dir
            assert inst_a.namespace.sqlite_dir != inst_b.namespace.sqlite_dir
            assert inst_a.namespace.screenshots_dir != inst_b.namespace.screenshots_dir
            checks += 6

            # 3. Real bound HTTP /json/version responds with honest KovaUI product (never Chrome)
            for inst in (inst_a, inst_b):
                url = inst.manifest["endpoint"]["http_discovery_url"] + "/json/version"
                with urllib.request.build_opener(urllib.request.ProxyHandler({})).open(url, timeout=1.0) as resp:
                    ver = json.loads(resp.read().decode("utf-8"))
                assert ver["Browser"].startswith("KovaUI/")
                assert "Chrome" not in ver["Browser"]
                assert ver["Protocol-Version"] == "1.3"
                checks += 3

            # 4. Cache hit (identical build_identity) still maps source path to current worktree
            assert inst_a.manifest["identity"]["build_identity"] == inst_b.manifest["identity"]["build_identity"]
            assert inst_a.resolve_source_path("examples/showcase/main.kova").startswith(os.path.realpath(str(wt_a)))
            assert inst_b.resolve_source_path("examples/showcase/main.kova").startswith(os.path.realpath(str(wt_b)))
            checks += 3

            # 5. Ambiguous discovery across 2 same-name apps raises AMBIGUOUS_INSTANCE
            raised = False
            try:
                discover_instances(state_root, app_name="settings_app", require_unique=True)
            except AmbiguousInstanceError as exc:
                assert exc.error_code == "AMBIGUOUS_INSTANCE"
                assert len(exc.candidates) == 2
                raised = True
            assert raised
            checks += 3

            # 6. Scoped discovery by worktree_root or run_id resolves uniquely
            found_a = discover_instances(state_root, worktree_root=wt_a, app_name="settings_app")
            assert len(found_a) == 1 and found_a[0]["identity"]["application_run_id"] == inst_a.namespace.application_run_id
            found_b = discover_instances(state_root, run_id=inst_b.namespace.application_run_id)
            assert len(found_b) == 1 and found_b[0]["identity"]["worktree_id"] == inst_b.namespace.worktree_id
            checks += 2

            # 7. Repeated launch in the same worktree is distinguishable
            inst_a2 = launch_isolated_instance(
                state_root=state_root,
                worktree_root=wt_a,
                app_name="settings_app",
                source_revision="362c6ca1",
                build_identity=shared_build,
            )
            try:
                assert inst_a2.namespace.application_run_id != inst_a.namespace.application_run_id
                assert inst_a2.manifest["endpoint"]["port"] != inst_a.manifest["endpoint"]["port"]
                raised_dup = False
                try:
                    discover_instances(state_root, worktree_root=wt_a, app_name="settings_app", require_unique=True)
                except AmbiguousInstanceError:
                    raised_dup = True
                assert raised_dup
                checks += 3
            finally:
                inst_a2.stop()

            # 8. Stale dead-PID manifest is detected and never killed/misconnected
            stale_dead = json.loads(json.dumps(inst_a.manifest))
            stale_dead["process"]["pid"] = 99999999
            assert verify_instance_ownership(stale_dead) == "stale_dead_pid"
            assert safe_terminate_owned_manifest(stale_dead) == "refused:stale_dead_pid"
            checks += 2

            # 9. PID-reuse / wrong run_token manifest is refused without killing live process
            stale_reused = json.loads(json.dumps(inst_a.manifest))
            stale_reused["process"]["run_token"] = "tok_forged_or_recycled_pid_0000"
            assert verify_instance_ownership(stale_reused) == "pid_reused_or_unowned"
            assert safe_terminate_owned_manifest(stale_reused) == "refused:pid_reused_or_unowned"
            checks += 2

            # 10. Deleted/moved worktree directory is detected cleanly
            wt_tmp = tmp_path / "wt-moved"
            wt_tmp.mkdir()
            inst_m = launch_isolated_instance(state_root=state_root, worktree_root=wt_tmp, app_name="moved_app")
            try:
                shutil.rmtree(wt_tmp)
                assert verify_instance_ownership(inst_m.manifest) == "worktree_missing"
                checks += 1
            finally:
                inst_m.stop()

            # 11. Atomic manifest write leaves zero .tmp files
            tmp_files = list(state_root.rglob("*.tmp"))
            assert tmp_files == []
            checks += 1

            # 12. Same app name containing dots and spaces uses unified sanitization for dir & discovery
            dotted_app = "Kova.UI Demo App 1.2"
            assert sanitize_app_name(dotted_app) == "Kova_UI_Demo_App_1_2"
            inst_dot_a = launch_isolated_instance(
                state_root=state_root,
                worktree_root=wt_a,
                app_name=dotted_app,
                source_revision="362c6ca1",
                build_identity=shared_build,
            )
            inst_dot_b = launch_isolated_instance(
                state_root=state_root,
                worktree_root=wt_b,
                app_name=dotted_app,
                source_revision="362c6ca1",
                build_identity=shared_build,
            )
            try:
                assert inst_dot_a.namespace.run_dir.parent.name == sanitize_app_name(dotted_app)
                assert inst_dot_b.namespace.run_dir.parent.name == sanitize_app_name(dotted_app)
                raised_dot = False
                try:
                    discover_instances(state_root, app_name=dotted_app, require_unique=True)
                except AmbiguousInstanceError as exc:
                    assert exc.error_code == "AMBIGUOUS_INSTANCE"
                    assert len(exc.candidates) == 2
                    raised_dot = True
                assert raised_dot
                found_dot_a = discover_instances(state_root, worktree_root=wt_a, app_name=dotted_app)
                assert len(found_dot_a) == 1
                assert found_dot_a[0]["identity"]["application_run_id"] == inst_dot_a.namespace.application_run_id
                found_dot_b = discover_instances(state_root, worktree_root=wt_b, app_name=dotted_app)
                assert len(found_dot_b) == 1
                assert found_dot_b[0]["identity"]["application_run_id"] == inst_dot_b.namespace.application_run_id
                assert discover_instances(state_root, worktree_root=wt_a, app_name="Kova.UI Other App") == []
                checks += 7
            finally:
                inst_dot_a.stop()
                inst_dot_b.stop()

            # 13. Start time read failure returns None / unverifiable (never falls back to current process time)
            assert get_process_start_time_ns(99999999) is None
            assert get_process_start_time_ns(0) is None
            assert get_process_start_time_ns(-1) is None
            with mock.patch.object(launcher_mod, "get_process_start_time_ns", return_value=None):
                assert verify_instance_ownership(inst_a.manifest) == "start_time_unverifiable"
                assert safe_terminate_owned_manifest(inst_a.manifest) == "refused:start_time_unverifiable"
            checks += 5

            # 14. Unreachable /health endpoint refuses ownership and termination
            unreachable = json.loads(json.dumps(inst_a.manifest))
            dead_port = _unused_loopback_port()
            unreachable["endpoint"]["port"] = dead_port
            unreachable["endpoint"]["http_discovery_url"] = f"http://127.0.0.1:{dead_port}"
            assert verify_instance_ownership(unreachable) == "endpoint_unreachable"
            assert safe_terminate_owned_manifest(unreachable) == "refused:endpoint_unreachable"
            checks += 2

            # 15. Self-PID manifest is refused by safe_terminate_owned_manifest
            assert int(inst_a.manifest["process"]["pid"]) == os.getpid()
            assert verify_instance_ownership(inst_a.manifest) == "live_owned"
            assert safe_terminate_owned_manifest(inst_a.manifest) == "refused:self_process"
            checks += 2

            # 16. Forged file:// URL (with matching static health JSON) & non-loopback URLs are rejected
            spoof_dir = tmp_path / "spoof_file_health"
            spoof_dir.mkdir()
            (spoof_dir / "health").write_text(
                json.dumps(
                    {
                        "application_run_id": inst_a.manifest["identity"]["application_run_id"],
                        "worktree_id": inst_a.manifest["identity"]["worktree_id"],
                        "worktree_root": inst_a.manifest["identity"]["worktree_root"],
                        "pid": inst_a.manifest["process"]["pid"],
                        "start_time_ns": inst_a.manifest["process"]["start_time_ns"],
                        "run_token": inst_a.manifest["process"]["run_token"],
                    }
                ),
                encoding="utf-8",
            )
            bad_urls = [
                spoof_dir.as_uri(),
                f"http://example.com:{inst_a.manifest['endpoint']['port']}",
                f"https://127.0.0.1:{inst_a.manifest['endpoint']['port']}",
                f"http://127.0.0.1:{inst_a.manifest['endpoint']['port']}/extra",
                f"http://127.0.0.1:{inst_a.manifest['endpoint']['port']}?foo=bar",
                "http://127.0.0.1:99999",
                f"http://user@127.0.0.1:{inst_a.manifest['endpoint']['port']}",
            ]
            for bad_url in bad_urls:
                forged = json.loads(json.dumps(inst_a.manifest))
                forged["endpoint"]["http_discovery_url"] = bad_url
                assert verify_instance_ownership(forged) == "endpoint_unreachable", f"failed to reject {bad_url}"
                assert safe_terminate_owned_manifest(forged) == "refused:endpoint_unreachable"
                checks += 2

            # 17. Strict type guards: bool pid/start_time_ns and null run_token are rejected
            bool_pid = json.loads(json.dumps(inst_a.manifest))
            bool_pid["process"]["pid"] = True
            assert verify_instance_ownership(bool_pid) == "stale_dead_pid"
            assert safe_terminate_owned_manifest(bool_pid) == "refused:stale_dead_pid"

            bool_start = json.loads(json.dumps(inst_a.manifest))
            bool_start["process"]["start_time_ns"] = True
            assert verify_instance_ownership(bool_start) == "start_time_unverifiable"
            assert safe_terminate_owned_manifest(bool_start) == "refused:start_time_unverifiable"

            null_tok = json.loads(json.dumps(inst_a.manifest))
            null_tok["process"]["run_token"] = None
            assert verify_instance_ownership(null_tok) == "pid_reused_or_unowned"
            assert safe_terminate_owned_manifest(null_tok) == "refused:pid_reused_or_unowned"
            checks += 6

            # 18. Empty app_name="" filters symmetrically to "_" and corrupt/non-dict JSON manifests are skipped
            assert sanitize_app_name("") == "_"
            inst_empty = launch_isolated_instance(
                state_root=state_root,
                worktree_root=wt_a,
                app_name="",
                source_revision="362c6ca1",
                build_identity=shared_build,
            )
            try:
                assert inst_empty.namespace.run_dir.parent.name == "_"
                found_empty = discover_instances(state_root, worktree_root=wt_a, app_name="")
                assert len(found_empty) == 1
                assert found_empty[0]["identity"]["application_run_id"] == inst_empty.namespace.application_run_id

                # Inject corrupt / non-dict JSON manifests in state_root; discovery must not crash
                corrupt_dir = state_root / inst_a.namespace.worktree_id / "corrupt_app" / "run_corrupt_list"
                corrupt_dir.mkdir(parents=True, exist_ok=True)
                (corrupt_dir / "run-manifest.json").write_text("[]\n", encoding="utf-8")
                null_dir = state_root / inst_a.namespace.worktree_id / "corrupt_app" / "run_corrupt_null"
                null_dir.mkdir(parents=True, exist_ok=True)
                (null_dir / "run-manifest.json").write_text("null\n", encoding="utf-8")
                bad_dir = state_root / inst_a.namespace.worktree_id / "corrupt_app" / "run_corrupt_syntax"
                bad_dir.mkdir(parents=True, exist_ok=True)
                (bad_dir / "run-manifest.json").write_text("{not valid json", encoding="utf-8")

                found_after_corrupt = discover_instances(state_root, worktree_root=wt_a, app_name="")
                assert len(found_after_corrupt) == 1
                assert found_after_corrupt[0]["identity"]["application_run_id"] == inst_empty.namespace.application_run_id
                checks += 5
            finally:
                inst_empty.stop()

        finally:
            inst_a.stop()
            inst_b.stop()

        # 19. Pure Kova syntax hygiene check
        kova_src = (REPO_ROOT / "x/ui/dev_isolation.kova").read_text(encoding="utf-8")
        code_only = "\n".join(line.split("//")[0] for line in kova_src.splitlines())
        for sym in ("struct RunNamespace", "struct BoundEndpoint", "fn are_runs_isolated", "fn can_safely_terminate"):
            assert sym in kova_src
            checks += 1
        for forbidden in ("::", "orelse", "++"):
            assert forbidden not in code_only
            checks += 1

    print(f"PASS ui-w1-worktree-isolation (KOV-603): {checks} checks")
    return 0


class TestWorktreeIsolation(unittest.TestCase):
    def test_worktree_isolation_suite(self) -> None:
        self.assertEqual(main(), 0)


if __name__ == "__main__":
    sys.exit(main())

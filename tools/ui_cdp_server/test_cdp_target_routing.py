#!/usr/bin/env python3
"""KOV-607 (UI N3): Wire-level raw CDP WebSocket discovery, Target & routing regression suite."""

from __future__ import annotations

import json
import pathlib
import sys
import urllib.request

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))

from tools.ui_cdp_server.cdp_server import NativeCdpServer  # noqa: E402
from tools.ui_cdp_server.ws_transport import RawCdpClient  # noqa: E402


def main() -> int:
    checks = 0
    srv_a = NativeCdpServer(application_run_id="run_n3_alpha_0001")
    srv_b = NativeCdpServer(application_run_id="run_n3_beta_0001")
    try:
        tid_a1 = srv_a.add_target("Alpha Main")
        tid_b1 = srv_b.add_target("Beta Main")

        # 1. HTTP /json/version reports honest KovaUI product (never Chrome) and distinct endpoints
        for srv in (srv_a, srv_b):
            with urllib.request.urlopen(srv.http_url + "/json/version", timeout=1.0) as resp:
                v = json.loads(resp.read().decode("utf-8"))
            assert v["Browser"].startswith("KovaUI/") and "Chrome" not in v["Browser"]
            assert v["Protocol-Version"] == "1.3"
            checks += 2
        assert srv_a.port != srv_b.port
        checks += 1

        # 2. HTTP /json/list isolates targets across two instances
        with urllib.request.urlopen(srv_a.http_url + "/json/list", timeout=1.0) as resp:
            list_a = json.loads(resp.read().decode("utf-8"))
        with urllib.request.urlopen(srv_b.http_url + "/json/list", timeout=1.0) as resp:
            list_b = json.loads(resp.read().decode("utf-8"))
        assert len(list_a) == 1 and list_a[0]["id"] == tid_a1
        assert len(list_b) == 1 and list_b[0]["id"] == tid_b1
        checks += 2

        # 3. Raw WebSocket client discovery + dynamic targetCreated/targetDestroyed events
        c1 = RawCdpClient("127.0.0.1", srv_a.port, srv_a.ws_browser_path)
        c2 = RawCdpClient("127.0.0.1", srv_a.port, srv_a.ws_browser_path)
        try:
            r_disc = c1.send_command("Target.setDiscoverTargets", {"discover": True})
            assert "result" in r_disc
            ev = c1.drain_event()
            assert ev is not None and ev["method"] == "Target.targetCreated"
            assert ev["params"]["targetInfo"]["targetId"] == tid_a1
            checks += 2

            # Multi-client ownership: c1 gets controller, c2 gets observer on same target
            r_att1 = c1.send_command("Target.attachToTarget", {"targetId": tid_a1})
            sid1 = r_att1["result"]["sessionId"]
            assert sid1 != srv_a.application_run_id
            assert r_att1["result"]["role"] == "controller"

            r_att2 = c2.send_command("Target.attachToTarget", {"targetId": tid_a1})
            sid2 = r_att2["result"]["sessionId"]
            assert sid2 != sid1 and r_att2["result"]["role"] == "observer"
            checks += 4

            # Unimplemented command returns -32601 METHOD_NOT_SUPPORTED (never empty {})
            r_unk = c1.send_command("Runtime.evaluate", {"expression": "1+1"}, session_id=sid1)
            assert "error" in r_unk and r_unk["error"]["code"] == -32601
            assert "METHOD_NOT_SUPPORTED" in r_unk["error"]["message"]
            checks += 2

            # Dynamic second window creation & destruction
            tid_a2 = srv_a.add_target("Alpha Modal", target_type="native_popup")
            ev_create = c1.drain_event()
            while ev_create and ev_create.get("method") != "Target.targetCreated":
                ev_create = c1.drain_event()
            assert ev_create is not None and ev_create["params"]["targetInfo"]["targetId"] == tid_a2

            r_att_m = c1.send_command("Target.attachToTarget", {"targetId": tid_a2})
            sid_m = r_att_m["result"]["sessionId"]
            assert srv_a.remove_target(tid_a2) is True
            # Stale session on destroyed target is rejected
            r_stale = c1.send_command("Page.captureScreenshot", {}, session_id=sid_m)
            assert "error" in r_stale and r_stale["error"]["code"] == -32002
            checks += 3

            # Double detach is deterministic error, never silent success
            r_det1 = c1.send_command("Target.detachFromTarget", {"sessionId": sid1})
            assert "result" in r_det1
            r_det2 = c1.send_command("Target.detachFromTarget", {"sessionId": sid1})
            assert "error" in r_det2 and r_det2["error"]["code"] == -32002
            checks += 2
        finally:
            c1.close()
            c2.close()

        # 4. Restarted server rejects old sessionId from previous run
        srv_restarted = NativeCdpServer(application_run_id="run_n3_alpha_0002")
        try:
            c_re = RawCdpClient("127.0.0.1", srv_restarted.port, srv_restarted.ws_browser_path)
            try:
                r_old = c_re.send_command("Page.captureScreenshot", {}, session_id=sid2)
                assert "error" in r_old and r_old["error"]["code"] == -32002
                checks += 1
            finally:
                c_re.close()
        finally:
            srv_restarted.close()

        # 5. Pure Kova hygiene check
        kova_src = (REPO_ROOT / "x/ui/cdp_transport.kova").read_text(encoding="utf-8")
        code_only = "\n".join(line.split("//")[0] for line in kova_src.splitlines())
        assert "fn can_dispatch_control_action" in kova_src
        for forbidden in ("::", "orelse", "++"):
            assert forbidden not in code_only
        checks += 4
    finally:
        srv_a.close()
        srv_b.close()

    print(f"PASS ui-n3-cdp-target-routing (KOV-607): wire-level WS + HTTP discovery, {checks} checks")
    return 0


if __name__ == "__main__":
    sys.exit(main())

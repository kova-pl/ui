#!/usr/bin/env python3
"""KOV-609 (UI N5): Targeted in-instance CDP Input hit-test, occlusion, disabled, scroll & cleanup suite."""

from __future__ import annotations

import pathlib
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))

from tools.ui_cdp_server.cdp_server import NativeCdpServer  # noqa: E402
from tools.ui_cdp_server.dom_ax_adapter import DomAxAdapter  # noqa: E402
from tools.ui_cdp_server.input_adapter import TargetedInputAdapter  # noqa: E402
from tools.ui_cdp_server.ws_transport import RawCdpClient  # noqa: E402


def main() -> int:
    checks = 0
    srv = NativeCdpServer(application_run_id="run_n5_input_0001")
    dom = DomAxAdapter("wt_1a2b3c4d5e6f708192a3b4c5d6e7f809", "362c6ca1", "bld_11111111111111112222222222222222")
    inp = TargetedInputAdapter(dom)
    dom.attach_to_server(srv)
    inp.attach_to_server(srv)

    clicks: dict[int, int] = {}

    def record_click(node) -> None:
        clicks[node.backend_node_id] = clicks.get(node.backend_node_id, 0) + 1

    try:
        tid = srv.add_target("Form & Modal Window")
        btn_ok = dom.mount_node(
            tid, "Button", "btn_ok", "gtk_btn_1", "button", "Save",
            {"x": 20.0, "y": 20.0, "width": 100.0, "height": 32.0}, enabled=True, z_index=1,
        )
        btn_disabled = dom.mount_node(
            tid, "Button", "btn_dis", "gtk_btn_2", "button", "Delete (Disabled)",
            {"x": 20.0, "y": 70.0, "width": 100.0, "height": 32.0}, enabled=False, z_index=1,
        )
        input_email = dom.mount_node(
            tid, "TextField", "inp_email", "gtk_entry_1", "textbox", "Email",
            {"x": 20.0, "y": 120.0, "width": 200.0, "height": 32.0}, enabled=True, z_index=1,
        )
        btn_scrolled = dom.mount_node(
            tid, "Button", "btn_bottom", "gtk_btn_3", "button", "Load More",
            {"x": 20.0, "y": 520.0, "width": 120.0, "height": 32.0}, enabled=True, z_index=1,
        )
        for nid in (btn_ok, btn_disabled, input_email, btn_scrolled):
            inp.on_click(nid, record_click)

        ctrl = RawCdpClient("127.0.0.1", srv.port, srv.ws_browser_path)
        obs = RawCdpClient("127.0.0.1", srv.port, srv.ws_browser_path)
        try:
            sid_ctrl = ctrl.send_command("Target.attachToTarget", {"targetId": tid})["result"]["sessionId"]
            sid_obs = obs.send_command("Target.attachToTarget", {"targetId": tid})["result"]["sessionId"]

            # 1. Observer cannot dispatch input
            r_obs = obs.send_command("Input.dispatchMouseEvent", {"type": "mousePressed", "x": 50, "y": 30}, session_id=sid_obs)
            assert "error" in r_obs and r_obs["error"]["code"] == -32006
            checks += 1

            # 2. Controller click on enabled button -> real hit-test + explicit action_delivered != business_outcome
            ctrl.send_command("Input.dispatchMouseEvent", {"type": "mousePressed", "x": 50, "y": 30, "button": "left"}, session_id=sid_ctrl)
            r_up = ctrl.send_command("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": 50, "y": 30, "button": "left"}, session_id=sid_ctrl)
            assert r_up["result"]["hitBackendNodeId"] == btn_ok
            assert r_up["result"]["action_delivered"] == "dispatched"
            assert r_up["result"]["business_outcome"] == "not_checked"
            assert clicks.get(btn_ok) == 1
            checks += 4

            # 3. Click on disabled button is rejected and NEVER invokes callback
            r_dis = ctrl.send_command("Input.dispatchMouseEvent", {"type": "mousePressed", "x": 50, "y": 80, "button": "left"}, session_id=sid_ctrl)
            assert "error" in r_dis and r_dis["error"]["code"] == -32006
            assert clicks.get(btn_disabled, 0) == 0
            checks += 2

            # 4. Occlusion: mount higher-z modal overlay over btn_ok -> click hits overlay, NOT btn_ok
            overlay = dom.mount_node(
                tid, "ModalOverlay", "modal_1", "gtk_modal_1", "dialog", "Confirm Modal",
                {"x": 0.0, "y": 0.0, "width": 320.0, "height": 240.0}, enabled=True, z_index=10,
            )
            ctrl.send_command("Input.dispatchMouseEvent", {"type": "mousePressed", "x": 50, "y": 30, "button": "left"}, session_id=sid_ctrl)
            r_occ = ctrl.send_command("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": 50, "y": 30, "button": "left"}, session_id=sid_ctrl)
            assert r_occ["result"]["hitBackendNodeId"] == overlay
            assert clicks.get(btn_ok) == 1  # unchanged!
            dom.unmount_node(overlay)
            checks += 2

            # 5. Focus textbox via click, then insertText
            ctrl.send_command("Input.dispatchMouseEvent", {"type": "mousePressed", "x": 50, "y": 130, "button": "left"}, session_id=sid_ctrl)
            ctrl.send_command("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": 50, "y": 130, "button": "left"}, session_id=sid_ctrl)
            r_txt = ctrl.send_command("Input.insertText", {"text": "dev@kova-lang.org"}, session_id=sid_ctrl)
            assert r_txt["result"]["value"] == "dev@kova-lang.org"
            assert dom.get_node(input_email).value == "dev@kova-lang.org"
            checks += 2

            # 6. Scroll wheel shifts hit-test coordinates to reach y=520 button
            ctrl.send_command("Input.dispatchMouseEvent", {"type": "mouseWheel", "deltaX": 0, "deltaY": 500}, session_id=sid_ctrl)
            ctrl.send_command("Input.dispatchMouseEvent", {"type": "mousePressed", "x": 50, "y": 30, "button": "left"}, session_id=sid_ctrl)
            r_scr = ctrl.send_command("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": 50, "y": 30, "button": "left"}, session_id=sid_ctrl)
            assert r_scr["result"]["hitBackendNodeId"] == btn_scrolled
            assert clicks.get(btn_scrolled) == 1
            checks += 2

            # 7. Cancel/disconnect leaves zero stuck pointer or key state
            ctrl.send_command("Input.dispatchMouseEvent", {"type": "mousePressed", "x": 50, "y": 30, "button": "left"}, session_id=sid_ctrl)
            ctrl.send_command("Input.dispatchKeyEvent", {"type": "keyDown", "key": "Shift"}, session_id=sid_ctrl)
            cleaned = inp.cancel_all_gestures(tid)
            assert cleaned["released_buttons"] == 1 and cleaned["released_keys"] == 1
            assert inp.get_active_gestures(tid) == {"buttons": [], "keys": []}
            checks += 2
        finally:
            ctrl.close()
            obs.close()

        # 8. Pure Kova hygiene check
        kova_src = (REPO_ROOT / "x/ui/cdp_input.kova").read_text(encoding="utf-8")
        code_only = "\n".join(line.split("//")[0] for line in kova_src.splitlines())
        assert "fn evaluate_hit_verdict" in kova_src
        for forbidden in ("::", "orelse", "++"):
            assert forbidden not in code_only
        checks += 4
    finally:
        srv.close()

    print(f"PASS ui-n5-targeted-input-hittest (KOV-609): {checks} checks")
    return 0


if __name__ == "__main__":
    sys.exit(main())

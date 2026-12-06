#!/usr/bin/env python3
"""KOV-608 (UI N4): DOM/AX projection, generational node retirement & provenance regression suite."""

from __future__ import annotations

import pathlib
import sys

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO_ROOT))

from tools.ui_cdp_server.cdp_server import NativeCdpServer  # noqa: E402
from tools.ui_cdp_server.dom_ax_adapter import DomAxAdapter  # noqa: E402
from tools.ui_cdp_server.ws_transport import RawCdpClient  # noqa: E402


def main() -> int:
    checks = 0
    srv = NativeCdpServer(application_run_id="run_n4_dom_0001")
    adapter = DomAxAdapter(
        worktree_id="wt_1a2b3c4d5e6f708192a3b4c5d6e7f809",
        source_revision="362c6ca1",
        build_identity="bld_11111111111111112222222222222222",
    )
    adapter.attach_to_server(srv)

    try:
        tid = srv.add_target("Virtualized List Window")
        list_id = adapter.mount_node(
            tid, "VirtualList", "list_main", "gtk_listbox_0", "list", "Orders",
            {"x": 10.0, "y": 40.0, "width": 300.0, "height": 200.0},
            file="examples/showcase/main.kova", line=20, column=5,
        )
        # 3 repeated instances of the SAME template
        r1 = adapter.mount_node(
            tid, "OrderRow", "row_key_101", "gtk_row_1", "listitem", "Order #101",
            {"x": 10.0, "y": 40.0, "width": 300.0, "height": 32.0}, parent_id=list_id,
            file="examples/showcase/main.kova", line=35, column=9,
        )
        r2 = adapter.mount_node(
            tid, "OrderRow", "row_key_102", "gtk_row_2", "listitem", "Order #102",
            {"x": 10.0, "y": 72.0, "width": 300.0, "height": 32.0}, parent_id=list_id,
            file="examples/showcase/main.kova", line=35, column=9,
        )
        # Missing provenance native chrome node (must NOT guess file)
        chrome_id = adapter.mount_node(
            tid, "GtkHeaderBar", "chrome_0", "gtk_hdr_0", "banner", "Title",
            {"x": 0.0, "y": 0.0, "width": 320.0, "height": 32.0},
        )

        client = RawCdpClient("127.0.0.1", srv.port, srv.ws_browser_path)
        try:
            sid = client.send_command("Target.attachToTarget", {"targetId": tid})["result"]["sessionId"]

            # 1. DOM.getDocument and Accessibility.getFullAXTree return all nodes
            doc = client.send_command("DOM.getDocument", {}, session_id=sid)["result"]
            assert len(doc["root"]["children"]) == 2  # list + chrome
            ax = client.send_command("Accessibility.getFullAXTree", {}, session_id=sid)["result"]["nodes"]
            assert len(ax) == 4
            checks += 2

            # 2. Shared template instances are distinct by instanceId and backendNodeId
            p1 = client.send_command("KovaDev.getNodeProvenance", {"backendNodeId": r1}, session_id=sid)["result"]
            p2 = client.send_command("KovaDev.getNodeProvenance", {"backendNodeId": r2}, session_id=sid)["result"]
            assert p1["templateId"] == p2["templateId"] == "OrderRow"
            assert p1["instanceId"] != p2["instanceId"]
            assert p1["provenance"]["status"] == "resolved"
            assert p1["provenance"]["file"] == "examples/showcase/main.kova"
            checks += 4

            # 3. Missing provenance returns explicit missing + file=None (never guessed)
            pc = client.send_command("KovaDev.getNodeProvenance", {"backendNodeId": chrome_id}, session_id=sid)["result"]
            assert pc["provenance"]["status"] == "missing" and pc["provenance"]["file"] is None
            checks += 1

            # 4. List reorder + unmount/recreate NEVER aliases retired backendNodeId
            adapter.reorder_children(list_id, [r2, r1])
            adapter.unmount_node(r1)
            r1_recreated = adapter.mount_node(
                tid, "OrderRow", "row_key_101", "gtk_row_1", "listitem", "Order #101 (new)",
                {"x": 10.0, "y": 104.0, "width": 300.0, "height": 32.0}, parent_id=list_id,
                file="examples/showcase/main.kova", line=35, column=9,
            )
            assert r1_recreated != r1
            stale_box = client.send_command("DOM.getBoxModel", {"backendNodeId": r1}, session_id=sid)
            assert "error" in stale_box and stale_box["error"]["code"] == -32002
            live_box = client.send_command("DOM.getBoxModel", {"backendNodeId": r1_recreated}, session_id=sid)
            assert live_box["result"]["model"]["content"][1] == 104.0
            checks += 3

            # 5. Subsequent worktree edit does NOT mutate historical node's pinned source_revision
            adapter.advance_revision("deadbeef9999", "bld_99999999999999998888888888888888")
            p2_after = client.send_command("KovaDev.getNodeProvenance", {"backendNodeId": r2}, session_id=sid)["result"]
            assert p2_after["provenance"]["source_revision"] == "362c6ca1"
            r3_new = adapter.mount_node(
                tid, "OrderRow", "row_key_103", "gtk_row_3", "listitem", "Order #103",
                {"x": 10.0, "y": 136.0, "width": 300.0, "height": 32.0}, parent_id=list_id,
                file="examples/showcase/main.kova", line=35, column=9,
            )
            p3 = client.send_command("KovaDev.getNodeProvenance", {"backendNodeId": r3_new}, session_id=sid)["result"]
            assert p3["provenance"]["source_revision"] == "deadbeef9999"
            checks += 2
        finally:
            client.close()

        # 6. Pure Kova hygiene check
        kova_src = (REPO_ROOT / "x/ui/cdp_dom_ax.kova").read_text(encoding="utf-8")
        code_only = "\n".join(line.split("//")[0] for line in kova_src.splitlines())
        assert "fn is_valid_provenance" in kova_src
        for forbidden in ("::", "orelse", "++"):
            assert forbidden not in code_only
        checks += 4
    finally:
        srv.close()

    print(f"PASS ui-n4-dom-ax-provenance (KOV-608): {checks} checks")
    return 0


if __name__ == "__main__":
    sys.exit(main())

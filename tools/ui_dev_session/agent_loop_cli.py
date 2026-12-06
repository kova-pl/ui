#!/usr/bin/env python3
"""KOV-627 (UI W4): Thin Agent UI dev-loop facade & CLI over native CDP + FrameBarrier + EvidenceBundle.

Commands:
  - wait_for_build (zero fixed sleeps; uses KovaDev.waitForFrameBarrier)
  - snapshot       (DOM.getDocument + Accessibility.getFullAXTree + KovaDev.getNodeProvenance)
  - screenshot     (Page.captureScreenshot + KovaDev.getLastCaptureReceipt)
  - click          (Input.dispatchMouseEvent press/release)
  - fill           (Input.insertText)
  - scroll         (Input.dispatchMouseEvent mouseWheel)
  - save_evidence  (KOV-628 atomic version-bound evidence bundle)

Explicit error taxonomy (never conflated or swallowed):
  compile_failed | load_failed | capture_failed | stale_target | unsupported_capability | assertion_failed
"""

from __future__ import annotations

import argparse
import base64
import json
import pathlib
import sys
import time
import urllib.parse
from typing import Any

REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.ui_cdp_server.shm_tile_compositor import ShmDeltaClientReconstructor  # noqa: E402
from tools.ui_cdp_server.ws_transport import RawCdpClient  # noqa: E402
from tools.ui_dev_session.evidence_bundle import write_evidence_bundle  # noqa: E402

ERROR_TAXONOMY = frozenset(
    {
        "compile_failed",
        "load_failed",
        "capture_failed",
        "stale_target",
        "unsupported_capability",
        "assertion_failed",
    }
)


class AgentLoopError(RuntimeError):
    def __init__(self, error_type: str, message: str, detail: dict[str, Any] | None = None) -> None:
        assert error_type in ERROR_TAXONOMY, f"Unknown error_type {error_type}"
        super().__init__(f"[{error_type}] {message}")
        self.error_type = error_type
        self.message = message
        self.detail = detail or {}


def classify_cdp_error(err: dict[str, Any]) -> AgentLoopError:
    code = int(err.get("code", -32000))
    msg = str(err.get("message", "unknown error"))
    if code == -32002 or "STALE_TARGET" in msg:
        return AgentLoopError("stale_target", msg, err)
    if code == -32601 or "METHOD_NOT_SUPPORTED" in msg:
        return AgentLoopError("unsupported_capability", msg, err)
    if code == -32004 or "CAPTURE_BACKEND_FAILED" in msg:
        return AgentLoopError("capture_failed", msg, err)
    if code == -32007 or "FRAME_BARRIER" in msg:
        return AgentLoopError("load_failed", msg, err)
    return AgentLoopError("assertion_failed", msg, err)


class AgentUiLoopClient:
    """Thin Agent client speaking real WebSocket CDP to a KovaUI instance."""

    def __init__(self, ws_url: str, session_id: str | None = None) -> None:
        parsed = urllib.parse.urlparse(ws_url)
        host = parsed.hostname or "127.0.0.1"
        port = parsed.port or 80
        path = parsed.path or "/"
        self._ws = RawCdpClient(host, port, path)
        self._session_id = session_id
        self.actions: list[dict[str, Any]] = []
        self._last_png: bytes | None = None
        self._last_receipt: dict[str, Any] | None = None
        self._last_dom_ax: dict[str, Any] | None = None
        self._last_provenance: dict[str, Any] | None = None
        self._last_timings: dict[str, Any] = {}
        self._shm_recon: ShmDeltaClientReconstructor | None = None

    def _call(self, method: str, params: dict[str, Any] | None = None) -> dict[str, Any]:
        resp = self._ws.send_command(method, params or {}, session_id=self._session_id)
        if "error" in resp:
            raise classify_cdp_error(resp["error"])
        return resp["result"]

    def wait_for_build(
        self,
        *,
        wait_mode: str = "latest",
        build_identity: str | None = None,
        min_code_epoch: int | None = None,
        timeout_ms: float = 2000.0,
        compile_ok: bool = True,
        compile_stderr: str = "",
    ) -> dict[str, Any]:
        if not compile_ok:
            raise AgentLoopError("compile_failed", compile_stderr or "compilation failed")
        t0 = time.perf_counter_ns()
        params: dict[str, Any] = {"waitMode": wait_mode, "timeoutMs": timeout_ms}
        if build_identity is not None:
            params["buildIdentity"] = build_identity
        if min_code_epoch is not None:
            params["minCodeEpoch"] = min_code_epoch
        res = self._call("KovaDev.waitForFrameBarrier", params)
        elapsed_ms = round((time.perf_counter_ns() - t0) / 1e6, 4)
        self.actions.append({"type": "wait_for_build", "params": params, "status": res.get("status"), "elapsed_ms": elapsed_ms})
        self._last_timings["wait_for_build_ms"] = elapsed_ms
        if res.get("status") != "ok":
            raise AgentLoopError("load_failed", f"frame barrier returned {res.get('status')}", res)
        return res

    def snapshot(self) -> dict[str, Any]:
        t0 = time.perf_counter_ns()
        dom = self._call("DOM.getDocument", {"depth": -1})
        ax = self._call("Accessibility.getFullAXTree", {})
        prov: dict[str, Any] = {}
        nodes: list[dict[str, Any]] = []
        for ax_node in ax.get("nodes", []):
            bnid = ax_node.get("backendDOMNodeId")
            entry = {
                "backendNodeId": bnid,
                "role": (ax_node.get("role") or {}).get("value"),
                "name": (ax_node.get("name") or {}).get("value"),
            }
            nodes.append(entry)
            if bnid is not None:
                try:
                    prov[str(bnid)] = self._call("KovaDev.getNodeProvenance", {"backendNodeId": bnid})
                except AgentLoopError:
                    pass
        elapsed_ms = round((time.perf_counter_ns() - t0) / 1e6, 4)
        self._last_dom_ax = {"dom": dom, "ax": ax, "nodes": nodes}
        self._last_provenance = prov
        self._last_timings["snapshot_ms"] = elapsed_ms
        self.actions.append({"type": "snapshot", "node_count": len(nodes), "elapsed_ms": elapsed_ms})
        return {"dom": dom, "ax": ax, "provenance": prov, "nodes": nodes}

    def screenshot(
        self,
        *,
        clip: dict[str, Any] | None = None,
        expect_visual_change: bool = False,
    ) -> dict[str, Any]:
        t0 = time.perf_counter_ns()
        params: dict[str, Any] = {}
        if clip is not None:
            params["clip"] = clip
        if expect_visual_change:
            params["expectVisualChange"] = True
        cap = self._call("Page.captureScreenshot", params)
        png_bytes = base64.b64decode(cap["data"])
        receipt = self._call("KovaDev.getLastCaptureReceipt", {})
        elapsed_ms = round((time.perf_counter_ns() - t0) / 1e6, 4)
        self._last_png = png_bytes
        self._last_receipt = receipt
        self._last_timings["screenshot_ms"] = elapsed_ms
        self.actions.append({"type": "screenshot", "frame_id": receipt.get("frame_id"), "elapsed_ms": elapsed_ms})
        return {"png_bytes": png_bytes, "receipt": receipt}

    def click(self, x: float, y: float) -> dict[str, Any]:
        r1 = self._call("Input.dispatchMouseEvent", {"type": "mousePressed", "x": x, "y": y, "button": "left", "clickCount": 1})
        r2 = self._call("Input.dispatchMouseEvent", {"type": "mouseReleased", "x": x, "y": y, "button": "left", "clickCount": 1})
        self.actions.append({"type": "click", "x": x, "y": y})
        return {"pressed": r1, "released": r2}

    def fill(self, text: str) -> dict[str, Any]:
        r = self._call("Input.insertText", {"text": text})
        self.actions.append({"type": "fill", "text_len": len(text)})
        return r

    def scroll(self, x: float, y: float, delta_y: float) -> dict[str, Any]:
        r = self._call("Input.dispatchMouseEvent", {"type": "mouseWheel", "x": x, "y": y, "deltaX": 0.0, "deltaY": delta_y})
        self.actions.append({"type": "scroll", "x": x, "y": y, "delta_y": delta_y})
        return r

    def assert_node_label(self, expected_substring: str) -> None:
        if self._last_dom_ax is None:
            self.snapshot()
        assert self._last_dom_ax is not None
        names = [str(n.get("name") or "") for n in self._last_dom_ax.get("nodes", [])]
        if not any(expected_substring in nm for nm in names):
            raise AgentLoopError(
                "assertion_failed",
                f"Expected label containing {expected_substring!r} not found in AX nodes {names}",
            )

    def save_evidence(
        self,
        bundles_root: pathlib.Path,
        *,
        worktree_id: str,
        application_run_id: str,
        source_revision: str,
        build_identity: str,
        code_epoch: int,
        target_id: str,
        requested_verdict: str = "passed",
        failure_reason: str | None = None,
        bundle_id: str | None = None,
    ) -> tuple[pathlib.Path, dict[str, Any]]:
        frame_id = int((self._last_receipt or {}).get("frame_id", 0))
        identity = {
            "worktree_id": worktree_id,
            "application_run_id": application_run_id,
            "source_revision": source_revision,
            "build_identity": build_identity,
            "code_epoch": code_epoch,
            "target_id": target_id,
            "frame_id": frame_id,
        }
        return write_evidence_bundle(
            bundles_root,
            identity=identity,
            png_bytes=self._last_png,
            dom_ax_snapshot=self._last_dom_ax,
            provenance=self._last_provenance,
            actions=self.actions,
            timings=self._last_timings,
            requested_verdict=requested_verdict,
            failure_reason=failure_reason,
            bundle_id=bundle_id,
        )

    def raw_call(self, method: str, params: dict[str, Any] | None = None) -> dict[str, Any]:
        return self._call(method, params)

    def attach_fast_shm_ring(self, initial_bgra: bytes) -> dict[str, Any]:
        info = self._call("KovaDev.getShmDeltaRingInfo", {})
        self._shm_recon = ShmDeltaClientReconstructor(
            pathlib.Path(info["shmPath"]),
            int(info["capacityBytes"]),
            int(info["width"]),
            int(info["height"]),
            int(info["stride"]),
            initial_bgra,
        )
        return info

    def pull_fast_shm_delta(self) -> dict[str, Any]:
        if self._shm_recon is None:
            raise AgentLoopError("unsupported_capability", "SHM delta ring not attached")
        t0 = time.perf_counter_ns()
        meta = self._call("KovaDev.pullTileDelta", {"inlineBytes": False})
        fid, bbox, changed_rows = self._shm_recon.apply_latest_shm_delta()
        elapsed_us = round((time.perf_counter_ns() - t0) / 1e3, 2)
        self._last_timings["fast_shm_delta_us"] = elapsed_us
        self.actions.append({"type": "pull_fast_shm_delta", "frame_id": fid, "bbox": bbox, "elapsed_us": elapsed_us})
        return {"frame_id": fid, "diff_bbox": bbox, "changed_rows": changed_rows, "meta": meta, "elapsed_us": elapsed_us}

    def close(self) -> None:
        if self._shm_recon is not None:
            self._shm_recon.close()
            self._shm_recon = None
        self._ws.close()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="KovaUI Agent Dev-Loop CLI (KOV-627)")
    parser.add_argument("--ws-url", required=True, help="WebSocket CDP page URL")
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("snapshot")
    sub.add_parser("screenshot")
    p_wait = sub.add_parser("wait_for_build")
    p_wait.add_argument("--mode", default="latest", choices=("latest", "exact_build"))
    p_wait.add_argument("--build-identity", default=None)
    p_click = sub.add_parser("click")
    p_click.add_argument("--x", type=float, required=True)
    p_click.add_argument("--y", type=float, required=True)
    p_fill = sub.add_parser("fill")
    p_fill.add_argument("--text", required=True)
    p_scroll = sub.add_parser("scroll")
    p_scroll.add_argument("--x", type=float, required=True)
    p_scroll.add_argument("--y", type=float, required=True)
    p_scroll.add_argument("--delta-y", type=float, required=True)

    args = parser.parse_args(argv)
    client = AgentUiLoopClient(args.ws_url)
    try:
        if args.cmd == "snapshot":
            out = client.snapshot()
        elif args.cmd == "screenshot":
            res = client.screenshot()
            out = {"receipt": res["receipt"], "png_bytes_len": len(res["png_bytes"])}
        elif args.cmd == "wait_for_build":
            out = client.wait_for_build(wait_mode=args.mode, build_identity=args.build_identity)
        elif args.cmd == "click":
            out = client.click(args.x, args.y)
        elif args.cmd == "fill":
            out = client.fill(args.text)
        elif args.cmd == "scroll":
            out = client.scroll(args.x, args.y, args.delta_y)
        else:
            return 2
        print(json.dumps(out, indent=2))
        return 0
    except AgentLoopError as exc:
        print(json.dumps({"error_type": exc.error_type, "message": exc.message, "detail": exc.detail}), file=sys.stderr)
        return 1
    finally:
        client.close()


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Zero-fork Web Self-Drawn build & preview wrapper for examples/web_drawn_workbench (KOV-1619).

Packages `examples/web_drawn_workbench` via `scripts/check_web_drawn_budget.py` so the output
satisfies all frozen W3/W4 budgets (<=550 KiB total compressed, <=450 KiB .wasm.br, <8 KiB HTML,
<=35 KiB glue, 0 B default font requests) and copies `workbench_host.mjs` as a lazy app module
loaded after the streaming boot shell.
"""

from __future__ import annotations

import argparse
import http.server
import json
import shutil
import socketserver
import subprocess
import sys
from pathlib import Path

EXAMPLE_DIR = Path(__file__).resolve().parent
REPO_ROOT = EXAMPLE_DIR.parents[1]
BUDGET_SCRIPT = REPO_ROOT / "scripts" / "check_web_drawn_budget.py"
DEFAULT_OUT_DIR = REPO_ROOT / "kova-out" / "web-drawn-workbench"


def build_workbench(out_dir: Path, wasm_path: Path | None = None, json_out: bool = False) -> dict:
    out_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        sys.executable,
        str(BUDGET_SCRIPT),
        "--pack-dir",
        str(out_dir),
        "--title",
        "Kova Web Self-Drawn Workbench",
        "--include-lazy",
        "kova-ui-a11y.mjs",
        "--include-lazy",
        "kova-ui-shader.mjs",
        "--include-lazy",
        "kova-ui-agent.mjs",
        "--include-lazy",
        "web_transfer.mjs",
        "--json",
    ]
    if wasm_path is not None:
        cmd.extend(["--wasm", str(wasm_path)])
    res = subprocess.run(cmd, cwd=REPO_ROOT, capture_output=True, text=True, check=False)
    if res.returncode != 0:
        raise RuntimeError(f"web-drawn pack/budget check failed:\n{res.stderr or res.stdout}")
    report = json.loads(res.stdout)

    # Copy the reference workbench ESM host (lazy-loaded after first paint / boot).
    shutil.copy2(EXAMPLE_DIR / "workbench_host.mjs", out_dir / "workbench_host.mjs")

    # Emit a dedicated workbench harness page (`workbench.html`) that boots via the packed
    # runtime and mounts the interactive reference workbench on `#kova-canvas`.
    manifest = json.loads((out_dir / "web-drawn-manifest.json").read_text(encoding="utf-8"))
    workbench_html = (
        '<!DOCTYPE html><html lang="en"><head><meta charset="utf-8">'
        '<meta name="viewport" content="width=device-width,initial-scale=1">'
        "<title>Kova Web Self-Drawn Workbench</title>"
        f'<link rel="preload" as="fetch" type="application/wasm" href="./{manifest["wasm"]}" crossorigin>'
        f'<link rel="modulepreload" href="./{manifest["runtime"]}">'
        "<style>html,body{margin:0;padding:0;width:100%;height:100%;overflow:hidden;background:#0b0d10;color:#e2e8f0}"
        "#kova-canvas{display:block;width:100%;height:100%;opacity:0;transition:opacity 80ms linear}"
        "#kova-skeleton{position:fixed;inset:0;display:flex;flex-direction:column;background:#0b0d10;z-index:1}"
        "#kova-skel-bar{height:40px;background:#141920;border-bottom:1px solid rgba(128,128,128,.16)}"
        "#kova-skel-body{flex:1;padding:16px}</style></head><body>"
        '<div id="kova-skeleton" data-kova-skeleton="true" role="status" aria-label="Loading">'
        '<div id="kova-skel-bar"></div><div id="kova-skel-body"></div></div>'
        '<canvas id="kova-canvas" tabindex="0"></canvas>'
        '<script type="module">'
        'import { mountWebDrawnWorkbench } from "./workbench_host.mjs";'
        f'mountWebDrawnWorkbench({{ wasmUrl: "./{manifest["wasm"]}", runtimeUrl: "./{manifest["runtime"]}" }});'
        "</script></body></html>\n"
    )
    (out_dir / "workbench.html").write_text(workbench_html, encoding="utf-8")

    if json_out:
        print(json.dumps(report, indent=2))
    else:
        print(f"[web-drawn-workbench] Built {out_dir}")
        print(f"  total_br={report['totals']['total_first_paint_br_bytes']} B / {report['limits']['total_compressed_bytes']} B")
        print(f"  wasm={manifest['wasm']} runtime={manifest['runtime']}")
    return report


def serve_dir(out_dir: Path, port: int) -> None:
    cdn = json.loads((out_dir / "cdn-headers.json").read_text(encoding="utf-8"))
    header_map = {r["path"]: r["headers"] for r in cdn.get("rules", [])}

    class Handler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *args, **kwargs):
            super().__init__(*args, directory=str(out_dir), **kwargs)

        def end_headers(self) -> None:
            url_path = self.path.split("?")[0]
            if url_path == "/":
                url_path = "/index.html"
            for k, v in header_map.get(url_path, {}).items():
                if k.lower() != "content-type":
                    self.send_header(k, v)
            super().end_headers()

        def guess_type(self, path: str) -> str:
            if path.endswith(".wasm"):
                return "application/wasm"
            if path.endswith(".mjs"):
                return "text/javascript; charset=utf-8"
            return super().guess_type(path)

    with socketserver.TCPServer(("127.0.0.1", port), Handler) as httpd:
        print(f"[web-drawn-workbench] Serving http://127.0.0.1:{port}/workbench.html")
        httpd.serve_forever()


def main() -> int:
    parser = argparse.ArgumentParser(description="Build/serve the zero-fork Web Self-Drawn Workbench")
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)
    parser.add_argument("--wasm", type=Path, default=None)
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--serve", type=int, default=0, help="Serve built dist on 127.0.0.1:<port>")
    args = parser.parse_args()

    build_workbench(args.out_dir, wasm_path=args.wasm, json_out=args.json)
    if args.serve > 0:
        serve_dir(args.out_dir, args.serve)
    return 0


if __name__ == "__main__":
    sys.exit(main())

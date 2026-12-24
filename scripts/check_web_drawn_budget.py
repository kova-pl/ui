#!/usr/bin/env python3
"""Web Self-Drawn (`--target=web-drawn`) packager & <=550 KiB CI byte-budget ratchet (KOV-1618).

Enforces the frozen first-paint byte caps from `docs/web-self-drawn.md` and `KOV-1618`:
  - Total first-paint compressed transfer (`.br` and `.gz`): <= 550 KiB (563,200 B)
  - Wasm payload (`app.<hash>.wasm.br` / `.wasm.gz`):        <= 450 KiB (460,800 B)
  - Inline skeleton `index.html` (raw):                      <    8 KiB (  8,192 B)
  - Combined HTML + first-paint JS glue (`.br` and `.gz`):   <=  35 KiB ( 35,840 B)
  - Default first-paint font payload & requests:             ==   0 B   (0 requests)
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import re
import shutil
import sys
import tempfile
import subprocess
from html.parser import HTMLParser
from pathlib import Path
from typing import Any

try:
    import brotli  # type: ignore
except ImportError:  # pragma: no cover
    brotli = None

REPO_ROOT = Path(__file__).resolve().parents[1]
RUNTIME_DIR = REPO_ROOT / "web" / "runtime"

MAX_TOTAL_BYTES = 563_200  # 550 KiB
MAX_WASM_BR_BYTES = 460_800  # 450 KiB
MAX_HTML_RAW_BYTES = 8_192  # 8 KiB (strictly < 8192 B)
MAX_GLUE_BYTES = 35_840  # 35 KiB
MAX_DEFAULT_FONT_BYTES = 0

CORE_FIRST_PAINT_MODULES = (
    "kova-ui-wasm-mem.mjs",
    "kova-ui-surface.mjs",
    "kova-ui-shader.mjs",
)

# Shipped with every bundle, loaded only when the corresponding feature is used.
DEFAULT_LAZY_MODULES = (
    "kova-ui-text-pal.mjs",
    "kova-ui-ime.mjs",
    "kova-ui-offscreen.mjs",
)

OPTIONAL_LAZY_MODULES = (
    "kova-ui-a11y.mjs",
    "kova-ui-agent.mjs",
    "kova-ui-webmcp.mjs",
    "web_transfer.mjs",
)

REQUIRED_PACKAGE_EXPORTS = (
    "./boot",
    "./surface",
    "./shader",
    "./text-pal",
    "./ime",
    "./a11y",
    "./agent",
    "./transfer",
    "./wasm-mem",
    "./fonts/*",
)

FORBIDDEN_WASM_IMPORT_NAMESPACES = (
    b"env",
    b"wasi_snapshot_preview1",
    b"wasi_unstable",
    b"emscripten",
)

# Valid minimal freestanding wasm32 module:
# (module
#   (memory (export "memory") 1)
#   (func (export "kova_web_frame_tick") (param i64) (result i32) i32.const 0))
MINIMAL_FREESTANDING_WASM = bytes([
    0x00, 0x61, 0x73, 0x6D,  # magic: \0asm
    0x01, 0x00, 0x00, 0x00,  # version: 1
    # Type section (id=1): 1 type: (i64) -> (i32)
    0x01, 0x06, 0x01, 0x60, 0x01, 0x7E, 0x01, 0x7F,
    # Function section (id=3): 1 func of type 0
    0x03, 0x02, 0x01, 0x00,
    # Memory section (id=5): 1 memory, min=1 page
    0x05, 0x03, 0x01, 0x00, 0x01,
    # Export section (id=7): "memory" (mem 0) + "kova_web_frame_tick" (func 0)
    0x07, 0x20, 0x02,
    0x06, *b"memory", 0x02, 0x00,
    0x13, *b"kova_web_frame_tick", 0x00, 0x00,
    # Code section (id=10): 1 body: 0 locals, i32.const 0, end
    0x0A, 0x06, 0x01, 0x04, 0x00, 0x41, 0x00, 0x0B,
])


def sha256_short12(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()[:12]


def gzip_bytes(data: bytes) -> bytes:
    return gzip.compress(data, compresslevel=9, mtime=0)


def brotli_bytes(data: bytes) -> bytes:
    if brotli is not None:
        return brotli.compress(data, quality=11)
    # Fallback when brotli python module is absent: use gzip size as conservative upper bound.
    return gzip_bytes(data)


def render_index_html(
    title: str,
    wasm_file: str,
    runtime_file: str,
    data_url: str = "",
    theme: str = "dark",
) -> str:
    bg = "#f8fafc" if theme == "light" else "#0b0d10"
    bar_bg = "#e2e8f0" if theme == "light" else "#141920"
    fg = "#0f172a" if theme == "light" else "#e2e8f0"
    if data_url:
        boot_cfg = f'{{wasmUrl:"./{wasm_file}",dataUrl:{json.dumps(data_url)}}}'
    else:
        boot_cfg = f'{{wasmUrl:"./{wasm_file}"}}'
    return (
        f'<!DOCTYPE html><html lang="en"><head><meta charset="utf-8">'
        f'<meta name="viewport" content="width=device-width,initial-scale=1">'
        f"<title>{title}</title>"
        f'<link rel="preload" as="fetch" type="application/wasm" href="./{wasm_file}" crossorigin>'
        f'<link rel="modulepreload" href="./{runtime_file}">'
        f"<style>html,body{{margin:0;padding:0;width:100%;height:100%;overflow:hidden;background:{bg};"
        f"color:{fg};font-family:system-ui,-apple-system,sans-serif}}#kova-canvas{{display:block;width:100%;"
        f"height:100%;opacity:0;transition:opacity 80ms linear}}#kova-skeleton{{position:fixed;inset:0;"
        f"display:flex;flex-direction:column;background:{bg};z-index:1}}#kova-skel-bar{{height:40px;"
        f"background:{bar_bg};border-bottom:1px solid rgba(128,128,128,.16)}}#kova-skel-body{{flex:1;padding:16px}}</style>"
        f'</head><body><div id="kova-skeleton" data-kova-skeleton="true" role="status" aria-label="Loading">'
        f'<div id="kova-skel-bar"></div><div id="kova-skel-body"></div></div>'
        f'<canvas id="kova-canvas" tabindex="0"></canvas>'
        f'<script type="module">import{{bootWebDrawn}}from"./{runtime_file}";bootWebDrawn({boot_cfg});</script>'
        f"</body></html>\n"
    )


def build_cdn_headers(wasm_file: str, runtime_file: str, extra_js: list[str]) -> dict[str, Any]:
    rules: list[dict[str, Any]] = [
        {
            "path": "/index.html",
            "headers": {
                "Cache-Control": "no-cache",
                "Content-Type": "text/html; charset=utf-8",
            },
        },
        {
            "path": f"/{wasm_file}",
            "headers": {
                "Cache-Control": "public, max-age=31536000, immutable",
                "Content-Type": "application/wasm",
                "Cross-Origin-Resource-Policy": "cross-origin",
            },
        },
        {
            "path": f"/{wasm_file}.br",
            "headers": {
                "Cache-Control": "public, max-age=31536000, immutable",
                "Content-Type": "application/wasm",
                "Content-Encoding": "br",
                "Cross-Origin-Resource-Policy": "cross-origin",
            },
        },
        {
            "path": f"/{wasm_file}.gz",
            "headers": {
                "Cache-Control": "public, max-age=31536000, immutable",
                "Content-Type": "application/wasm",
                "Content-Encoding": "gzip",
                "Cross-Origin-Resource-Policy": "cross-origin",
            },
        },
        {
            "path": f"/{runtime_file}",
            "headers": {
                "Cache-Control": "public, max-age=31536000, immutable",
                "Content-Type": "text/javascript; charset=utf-8",
            },
        },
    ]
    for js_name in extra_js:
        rules.append({
            "path": f"/{js_name}",
            "headers": {
                "Cache-Control": "public, max-age=31536000, immutable",
                "Content-Type": "text/javascript; charset=utf-8",
            },
        })
    return {
        "schema": "kova.ui.web_drawn.cdn_headers.v1",
        "immutableCacheControl": "public, max-age=31536000, immutable",
        "wasmContentType": "application/wasm",
        "rules": rules,
    }


def pack_web_drawn_bundle(
    out_dir: Path,
    wasm_path: Path | None = None,
    title: str = "Kova UI",
    data_url: str = "",
    theme: str = "dark",
    include_lazy: tuple[str, ...] = (),
) -> dict[str, Any]:
    """Assemble a self-contained, static-hostable `--target=web-drawn` bundle directory."""
    out_dir.mkdir(parents=True, exist_ok=True)
    wasm_bytes = wasm_path.read_bytes() if wasm_path is not None else MINIMAL_FREESTANDING_WASM
    wasm_hash = sha256_short12(wasm_bytes)
    wasm_file = f"app.{wasm_hash}.wasm"

    (out_dir / wasm_file).write_bytes(wasm_bytes)
    br_data = brotli_bytes(wasm_bytes)
    gz_data = gzip_bytes(wasm_bytes)
    (out_dir / f"{wasm_file}.br").write_bytes(br_data)
    (out_dir / f"{wasm_file}.gz").write_bytes(gz_data)

    boot_src = RUNTIME_DIR / "kova-ui-boot.mjs"
    if not boot_src.is_file():
        raise FileNotFoundError(f"Missing runtime boot module: {boot_src}")
    boot_bytes = boot_src.read_bytes()
    rt_hash = sha256_short12(boot_bytes)
    runtime_file = f"runtime.{rt_hash}.mjs"
    (out_dir / runtime_file).write_bytes(boot_bytes)

    copied_core: list[str] = []
    for mod in CORE_FIRST_PAINT_MODULES:
        src = RUNTIME_DIR / mod
        if not src.is_file():
            raise FileNotFoundError(f"Missing core runtime module: {src}")
        shutil.copy2(src, out_dir / mod)
        copied_core.append(mod)

    copied_lazy: list[str] = []
    include_lazy += DEFAULT_LAZY_MODULES
    if "kova-ui-agent.mjs" in include_lazy and "kova-ui-webmcp.mjs" not in include_lazy:
        include_lazy += ("kova-ui-webmcp.mjs",)
    for mod in dict.fromkeys(include_lazy):
        if mod in copied_core:
            continue
        src = RUNTIME_DIR / mod
        if not src.is_file():
            raise FileNotFoundError(f"Missing optional lazy module: {src}")
        shutil.copy2(src, out_dir / mod)
        copied_lazy.append(mod)

    html = render_index_html(title=title, wasm_file=wasm_file, runtime_file=runtime_file, data_url=data_url, theme=theme)
    (out_dir / "index.html").write_text(html, encoding="utf-8")

    cdn_headers = build_cdn_headers(wasm_file, runtime_file, copied_core + copied_lazy)
    (out_dir / "cdn-headers.json").write_text(json.dumps(cdn_headers, indent=2) + "\n", encoding="utf-8")

    manifest = {
        "schema": "kova.ui.web_drawn.manifest.v1",
        "target": "web-drawn",
        "deterministic": True,
        "entry_html": "index.html",
        "wasm": wasm_file,
        "wasm_br": f"{wasm_file}.br",
        "wasm_gz": f"{wasm_file}.gz",
        "wasm_sha256_short": wasm_hash,
        "wasm_raw_bytes": len(wasm_bytes),
        "wasm_br_bytes": len(br_data),
        "wasm_gz_bytes": len(gz_data),
        "runtime": runtime_file,
        "runtime_sha256_short": rt_hash,
        "core_modules": copied_core,
        "lazy_modules": copied_lazy,
        "default_font_requests": 0,
        "cdn_headers": "cdn-headers.json",
    }
    (out_dir / "web-drawn-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    return manifest


def parse_wasm_import_namespaces(wasm_bytes: bytes) -> list[str]:
    """Minimal Wasm binary import-section scanner to detect forbidden env/wasi imports."""
    if len(wasm_bytes) < 8 or wasm_bytes[:4] != b"\x00asm":
        return []
    pos = 8
    n = len(wasm_bytes)

    def read_u32_leb() -> int:
        nonlocal pos
        res = 0
        shift = 0
        while pos < n:
            b = wasm_bytes[pos]
            pos += 1
            res |= (b & 0x7F) << shift
            if not (b & 0x80):
                break
            shift += 7
        return res

    namespaces: list[str] = []
    while pos < n:
        sec_id = wasm_bytes[pos]
        pos += 1
        sec_len = read_u32_leb()
        sec_end = pos + sec_len
        if sec_id == 2:  # Import section
            count = read_u32_leb()
            for _ in range(count):
                if pos >= sec_end:
                    break
                mod_len = read_u32_leb()
                mod_name = wasm_bytes[pos:pos + mod_len].decode("utf-8", errors="replace")
                pos += mod_len
                field_len = read_u32_leb()
                pos += field_len
                if pos >= sec_end:
                    break
                kind = wasm_bytes[pos]
                pos += 1
                if kind == 0:  # func
                    read_u32_leb()
                elif kind == 1:  # table
                    pos += 1  # reftype
                    flags = read_u32_leb()
                    read_u32_leb()
                    if flags & 1:
                        read_u32_leb()
                elif kind == 2:  # mem
                    flags = read_u32_leb()
                    read_u32_leb()
                    if flags & 1:
                        read_u32_leb()
                elif kind == 3:  # global
                    pos += 2  # valtype + mut
                namespaces.append(mod_name)
        pos = sec_end
    return namespaces


def audit_package_json(repo_root: Path) -> list[str]:
    errors: list[str] = []
    pkg_path = repo_root / "web" / "runtime" / "package.json"
    if not pkg_path.is_file():
        return [f"missing {pkg_path}"]
    pkg = json.loads(pkg_path.read_text(encoding="utf-8"))
    exports = pkg.get("exports", {})
    if not isinstance(exports, dict):
        return ["web/runtime/package.json exports must be an object"]
    for sub in REQUIRED_PACKAGE_EXPORTS:
        if sub not in exports:
            errors.append(f"web/runtime/package.json missing required subpath export '{sub}'")
            continue
        target = str(exports[sub])
        if "*" not in target:
            resolved = pkg_path.parent / target
            if not resolved.is_file():
                errors.append(f"web/runtime/package.json export '{sub}' -> '{target}' does not exist")
    return errors


def audit_bundle(
    bundle_dir: Path,
    max_total_bytes: int = MAX_TOTAL_BYTES,
    max_wasm_br_bytes: int = MAX_WASM_BR_BYTES,
    max_html_raw_bytes: int = MAX_HTML_RAW_BYTES,
    max_glue_bytes: int = MAX_GLUE_BYTES,
    check_package_json: bool = True,
) -> tuple[bool, dict[str, Any]]:
    errors: list[str] = []
    if check_package_json:
        errors.extend(audit_package_json(REPO_ROOT))

    index_path = bundle_dir / "index.html"
    manifest_path = bundle_dir / "web-drawn-manifest.json"
    cdn_path = bundle_dir / "cdn-headers.json"

    if not index_path.is_file():
        errors.append("missing index.html")
    if not manifest_path.is_file():
        errors.append("missing web-drawn-manifest.json")
    if not cdn_path.is_file():
        errors.append("missing cdn-headers.json")

    if errors:
        return False, {"ok": False, "errors": errors}

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    cdn_headers = json.loads(cdn_path.read_text(encoding="utf-8"))
    html_bytes = index_path.read_bytes()
    html_text = html_bytes.decode("utf-8", errors="replace")

    class ModuleEntries(HTMLParser):
        def __init__(self) -> None:
            super().__init__()
            self.roots: list[str] = []
            self.inline: list[str] = []
            self.module_script = False

        def handle_starttag(self, tag: str, attrs: list[tuple[str, str | None]]) -> None:
            values = dict(attrs)
            if tag == "link" and "modulepreload" in (values.get("rel") or "").lower().split():
                self.roots.append(values.get("href") or "")
            if tag == "script" and (values.get("type") or "").lower() == "module":
                if values.get("src"):
                    self.roots.append(values["src"] or "")
                else:
                    self.module_script = True
                    self.inline.append("")

        def handle_data(self, data: str) -> None:
            if self.module_script:
                self.inline[-1] += data

        def handle_endtag(self, tag: str) -> None:
            if tag == "script":
                self.module_script = False

    entries = ModuleEntries()
    entries.feed(html_text)

    # 1. HTML shell checks (< 8 KiB, preload wasm, skeleton, 0 default font requests)
    if len(html_bytes) >= max_html_raw_bytes:
        errors.append(
            f"index.html raw size ({len(html_bytes)} B) must be strictly < {max_html_raw_bytes} B (8 KiB)"
        )
    if 'rel="preload"' not in html_text or 'type="application/wasm"' not in html_text:
        errors.append('index.html missing <link rel="preload" as="fetch" type="application/wasm" ...>')
    if "kova-skeleton" not in html_text:
        errors.append("index.html missing inline #kova-skeleton instant-paint shell")

    font_refs = re.findall(r"(?:@font-face|\.woff2?\b|\.ttf\b|\.otf\b)", html_text, flags=re.IGNORECASE)
    if font_refs:
        errors.append(f"default index.html must make 0 font requests, found: {font_refs}")

    for mod in DEFAULT_LAZY_MODULES:
        if not (bundle_dir / mod).is_file():
            errors.append(f"missing default lazy runtime module in bundle: {mod}")

    for lazy_mod in DEFAULT_LAZY_MODULES + OPTIONAL_LAZY_MODULES:
        if lazy_mod in html_text:
            errors.append(f"lazy extension '{lazy_mod}' must not be eagerly referenced in index.html")

    # 2. Fingerprinted Wasm + .br + .gz + runtime checks
    wasm_name = str(manifest.get("wasm", ""))
    runtime_name = str(manifest.get("runtime", ""))
    wasm_file = bundle_dir / wasm_name
    wasm_br_file = bundle_dir / f"{wasm_name}.br"
    wasm_gz_file = bundle_dir / f"{wasm_name}.gz"
    runtime_file = bundle_dir / runtime_name

    for label, fp in (
        ("wasm", wasm_file),
        ("wasm.br", wasm_br_file),
        ("wasm.gz", wasm_gz_file),
        ("runtime", runtime_file),
    ):
        if not fp.is_file():
            errors.append(f"missing fingerprinted {label} artifact: {fp.name}")

    wasm_raw_bytes = wasm_file.read_bytes() if wasm_file.is_file() else b""
    wasm_br_size = wasm_br_file.stat().st_size if wasm_br_file.is_file() else 0
    wasm_gz_size = wasm_gz_file.stat().st_size if wasm_gz_file.is_file() else 0

    if wasm_raw_bytes:
        if wasm_raw_bytes[:4] != b"\x00asm":
            errors.append(f"{wasm_name} does not start with valid Wasm magic header")
        expected_wasm_hash = sha256_short12(wasm_raw_bytes)
        if expected_wasm_hash not in wasm_name:
            errors.append(
                f"wasm fingerprint mismatch: filename '{wasm_name}' does not contain SHA-256 prefix '{expected_wasm_hash}'"
            )
        imported_ns = parse_wasm_import_namespaces(wasm_raw_bytes)
        for ns in imported_ns:
            if ns.encode("utf-8") in FORBIDDEN_WASM_IMPORT_NAMESPACES:
                errors.append(f"{wasm_name} imports forbidden namespace '{ns}'")

    if runtime_file.is_file():
        expected_rt_hash = sha256_short12(runtime_file.read_bytes())
        if expected_rt_hash not in runtime_name:
            errors.append(
                f"runtime fingerprint mismatch: filename '{runtime_name}' does not contain SHA-256 prefix '{expected_rt_hash}'"
            )

    # 3. CDN header manifest verification
    if cdn_headers.get("schema") != "kova.ui.web_drawn.cdn_headers.v1":
        errors.append("cdn-headers.json has unexpected schema")
    rules_by_path = {str(r.get("path")): r.get("headers", {}) for r in cdn_headers.get("rules", [])}
    wasm_hdrs = rules_by_path.get(f"/{wasm_name}", {})
    if "immutable" not in str(wasm_hdrs.get("Cache-Control", "")):
        errors.append(f"cdn-headers.json missing immutable Cache-Control for /{wasm_name}")
    if wasm_hdrs.get("Content-Type") != "application/wasm":
        errors.append(f"cdn-headers.json missing Content-Type: application/wasm for /{wasm_name}")
    if rules_by_path.get(f"/{wasm_name}.br", {}).get("Content-Encoding") != "br":
        errors.append(f"cdn-headers.json missing Content-Encoding: br for /{wasm_name}.br")
    if rules_by_path.get(f"/{wasm_name}.gz", {}).get("Content-Encoding") != "gzip":
        errors.append(f"cdn-headers.json missing Content-Encoding: gzip for /{wasm_name}.gz")

    # 4. Module-by-module byte breakdown ledger
    breakdown: list[dict[str, Any]] = []

    def record_item(path: Path, category: str, first_paint: bool) -> tuple[int, int, int]:
        raw = path.read_bytes()
        br = len(brotli_bytes(raw))
        gz = len(gzip_bytes(raw))
        breakdown.append({
            "file": path.name,
            "category": category,
            "first_paint": first_paint,
            "raw_bytes": len(raw),
            "br_bytes": br,
            "gz_bytes": gz,
        })
        return len(raw), br, gz

    html_raw, html_br, html_gz = record_item(index_path, "html_shell", True)

    js_raw_sum = 0
    js_br_sum = 0
    js_gz_sum = 0
    # Core modules are conservatively budgeted even when an HTML entry does not
    # import them. Discover their complete static closure and actual HTML roots.
    for mod in CORE_FIRST_PAINT_MODULES:
        if not (bundle_dir / mod).is_file():
            errors.append(f"missing core first-paint runtime module in bundle: {mod}")
    graph_input = {"directory": str(bundle_dir.resolve()), "roots": [runtime_name, *CORE_FIRST_PAINT_MODULES, *entries.roots], "inline": entries.inline}
    try:
        proc = subprocess.run(
            ["node", "--no-warnings", "--experimental-vm-modules", str(REPO_ROOT / "scripts" / "web_drawn_import_graph.mjs")],
            input=json.dumps(graph_input), text=True, capture_output=True, check=True,
        )
        graph = json.loads(proc.stdout)
        errors.extend(graph["errors"])
    except (OSError, subprocess.SubprocessError, ValueError) as exc:
        errors.append(f"could not inspect static module dependencies: {exc}")
        graph = {"files": []}
    first_paint_files = set(graph["files"])
    for mod in graph["files"]:
        mp = bundle_dir / mod
        if mp.is_file():
            r, b, g = record_item(mp, "js_first_paint_glue", True)
            js_raw_sum += r
            js_br_sum += b
            js_gz_sum += g

    breakdown.append({
        "file": wasm_name,
        "category": "wasm_payload",
        "first_paint": True,
        "raw_bytes": len(wasm_raw_bytes),
        "br_bytes": wasm_br_size,
        "gz_bytes": wasm_gz_size,
    })

    # Optional lazy modules (deferred, non-blocking)
    deferred_br = 0
    deferred_gz = 0
    for mod in DEFAULT_LAZY_MODULES + OPTIONAL_LAZY_MODULES:
        mp = bundle_dir / mod
        if mp.is_file() and mod not in first_paint_files:
            _, b, g = record_item(mp, "lazy_deferred_extension", False)
            deferred_br += b
            deferred_gz += g

    # Check for any unexpected default font files in bundle root
    font_files = [
        p for p in bundle_dir.iterdir()
        if p.is_file() and p.suffix.lower() in {".woff", ".woff2", ".ttf", ".otf"}
    ]
    default_font_bytes = sum(p.stat().st_size for p in font_files)
    if default_font_bytes > MAX_DEFAULT_FONT_BYTES:
        errors.append(
            f"default bundle root contains font files ({default_font_bytes} B); default font budget is 0 B"
        )

    glue_br = html_br + js_br_sum
    glue_gz = html_gz + js_gz_sum
    total_br = glue_br + wasm_br_size + default_font_bytes
    total_gz = glue_gz + wasm_gz_size + default_font_bytes

    if wasm_br_size > max_wasm_br_bytes:
        errors.append(f"wasm.br ({wasm_br_size} B) exceeds cap ({max_wasm_br_bytes} B)")
    if glue_br > max_glue_bytes:
        errors.append(f"HTML+JS glue .br ({glue_br} B) exceeds cap ({max_glue_bytes} B)")
    if glue_gz > max_glue_bytes:
        errors.append(f"HTML+JS glue .gz ({glue_gz} B) exceeds cap ({max_glue_bytes} B)")
    if total_br > max_total_bytes:
        errors.append(f"total first-paint .br ({total_br} B) exceeds cap ({max_total_bytes} B)")
    if total_gz > max_total_bytes:
        errors.append(f"total first-paint .gz ({total_gz} B) exceeds cap ({max_total_bytes} B)")

    report = {
        "ok": len(errors) == 0,
        "bundle_dir": str(bundle_dir),
        "brotli_available": brotli is not None,
        "limits": {
            "total_compressed_bytes": max_total_bytes,
            "wasm_br_bytes": max_wasm_br_bytes,
            "html_raw_bytes": max_html_raw_bytes,
            "html_plus_js_glue_bytes": max_glue_bytes,
            "default_font_bytes": MAX_DEFAULT_FONT_BYTES,
        },
        "totals": {
            "html_raw_bytes": html_raw,
            "html_br_bytes": html_br,
            "html_gz_bytes": html_gz,
            "js_first_paint_raw_bytes": js_raw_sum,
            "js_first_paint_br_bytes": js_br_sum,
            "js_first_paint_gz_bytes": js_gz_sum,
            "glue_br_bytes": glue_br,
            "glue_gz_bytes": glue_gz,
            "wasm_raw_bytes": len(wasm_raw_bytes),
            "wasm_br_bytes": wasm_br_size,
            "wasm_gz_bytes": wasm_gz_size,
            "default_font_bytes": default_font_bytes,
            "default_font_requests": len(font_refs),
            "total_first_paint_br_bytes": total_br,
            "total_first_paint_gz_bytes": total_gz,
            "deferred_lazy_br_bytes": deferred_br,
            "deferred_lazy_gz_bytes": deferred_gz,
        },
        "breakdown": breakdown,
        "errors": errors,
    }
    return len(errors) == 0, report


def print_human_report(report: dict[str, Any]) -> None:
    print("[web-drawn-budget] Module Breakdown Ledger:")
    print(f"  {'File':<32} {'Category':<24} {'Raw':>9} {'Brotli':>9} {'Gzip':>9} {'FirstPaint':>10}")
    for row in report.get("breakdown", []):
        fp = "yes" if row["first_paint"] else "lazy"
        print(
            f"  {row['file']:<32} {row['category']:<24} "
            f"{row['raw_bytes']:>8}B {row['br_bytes']:>8}B {row['gz_bytes']:>8}B {fp:>10}"
        )
    t = report.get("totals", {})
    lim = report.get("limits", {})
    if t:
        print("[web-drawn-budget] Summary:")
        print(f"  index.html raw          : {t['html_raw_bytes']:>7} B / < {lim['html_raw_bytes']} B")
        print(
            f"  HTML+JS glue (.br/.gz)  : {t['glue_br_bytes']:>7} B / {t['glue_gz_bytes']:>7} B "
            f"(cap <= {lim['html_plus_js_glue_bytes']} B)"
        )
        print(
            f"  Wasm payload (.br/.gz)  : {t['wasm_br_bytes']:>7} B / {t['wasm_gz_bytes']:>7} B "
            f"(cap <= {lim['wasm_br_bytes']} B)"
        )
        print(
            f"  Default fonts           : {t['default_font_bytes']:>7} B "
            f"({t['default_font_requests']} requests, cap == 0 B)"
        )
        print(
            f"  TOTAL first paint .br   : {t['total_first_paint_br_bytes']:>7} B / <= {lim['total_compressed_bytes']} B"
        )
        print(
            f"  TOTAL first paint .gz   : {t['total_first_paint_gz_bytes']:>7} B / <= {lim['total_compressed_bytes']} B"
        )
    for err in report.get("errors", []):
        print(f"[web-drawn-budget] ERROR: {err}", file=sys.stderr)
    status = "PASS" if report.get("ok") else "FAIL"
    print(f"[web-drawn-budget] {status}")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Kova UI web-drawn packager and <=550KiB CI budget ratchet")
    parser.add_argument("--bundle-dir", type=Path, help="Existing web-drawn bundle directory to audit")
    parser.add_argument("--pack-dir", type=Path, help="Pack a static-hostable web-drawn bundle into this directory and audit it")
    parser.add_argument("--wasm", type=Path, help="Optional .wasm binary to pack when using --pack-dir")
    parser.add_argument("--data-url", default="", help="Optional parallel initial data URL for index.html")
    parser.add_argument("--title", default="Kova UI", help="HTML document title")
    parser.add_argument("--include-lazy", action="append", default=[], help="Optional lazy runtime module to copy into bundle")
    parser.add_argument("--max-total-bytes", type=int, default=MAX_TOTAL_BYTES)
    parser.add_argument("--max-wasm-br-bytes", type=int, default=MAX_WASM_BR_BYTES)
    parser.add_argument("--max-html-bytes", type=int, default=MAX_HTML_RAW_BYTES)
    parser.add_argument("--max-glue-bytes", type=int, default=MAX_GLUE_BYTES)
    parser.add_argument("--json", action="store_true", help="Emit JSON report")
    parser.add_argument("--strict", action="store_true", help="Strict CI mode (default behavior)")
    args = parser.parse_args(argv)

    tmp_ctx = None
    try:
        if args.pack_dir is not None:
            bundle_dir = args.pack_dir
            pack_web_drawn_bundle(
                out_dir=bundle_dir,
                wasm_path=args.wasm,
                title=args.title,
                data_url=args.data_url,
                include_lazy=tuple(args.include_lazy),
            )
        elif args.bundle_dir is not None:
            bundle_dir = args.bundle_dir
        else:
            tmp_ctx = tempfile.TemporaryDirectory(prefix="kova-web-drawn-budget-")
            bundle_dir = Path(tmp_ctx.name)
            pack_web_drawn_bundle(
                out_dir=bundle_dir,
                wasm_path=args.wasm,
                title=args.title,
                data_url=args.data_url,
                include_lazy=tuple(args.include_lazy),
            )

        ok, report = audit_bundle(
            bundle_dir=bundle_dir,
            max_total_bytes=args.max_total_bytes,
            max_wasm_br_bytes=args.max_wasm_br_bytes,
            max_html_raw_bytes=args.max_html_bytes,
            max_glue_bytes=args.max_glue_bytes,
        )
        if args.json:
            print(json.dumps(report, indent=2))
        else:
            print_human_report(report)
        return 0 if ok else 1
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()


if __name__ == "__main__":
    sys.exit(main())

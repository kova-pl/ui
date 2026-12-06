#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0 OR MIT
"""Pure-Kova one-command Web application builder (KOV-704 / Web U2, zero C/C++ edits).

Consumes compiler ESM/Wasm artifacts + kova-web-manifest.v1 and emits:
- Zero-JS HTML for non-interactive SSG pages
- Controlled manifest-pinned bootstrap HTML for interactive SSG/SSR pages
- Root shell + history rewrite diagnostics for SPA apps
"""

from __future__ import annotations

import hashlib
import html
import json
import pathlib
import shutil
from typing import Any


class WebU2BuildError(Exception):
    def __init__(self, code: str, message: str) -> None:
        super().__init__(f"[{code}] {message}")
        self.code = code


def _sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def diagnose_spa_deeplink_hosting(host_cfg: dict[str, Any]) -> dict[str, Any]:
    has_rewrite = bool(host_cfg.get("spa_fallback_to_index_html", False))
    if not has_rewrite:
        return {
            "ok": False,
            "code": "KWU2_SPA_REWRITE_MISSING",
            "remediation": "Configure server/CDN rewrite `/* -> /index.html` (HTTP 200) for SPA deep links.",
        }
    return {"ok": True, "code": "OK"}


def build_web_release(project_spec: dict[str, Any], out_dir: pathlib.Path) -> dict[str, Any]:
    repo_root = pathlib.Path(__file__).resolve().parents[2]
    resume_src = repo_root / "x" / "ui" / "web" / "runtime" / "kova-web-resume.mjs"

    if out_dir.exists():
        shutil.rmtree(out_dir)
    (out_dir / "assets" / "chunks").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(resume_src, out_dir / "assets" / "kova-web-resume.mjs")

    partitions_out: dict[str, dict[str, Any]] = {}
    for p in project_spec["partitions"]:
        rel = f"assets/chunks/{p['filename']}"
        target = out_dir / rel
        if isinstance(p["content"], bytes):
            raw = p["content"]
            target.write_bytes(raw)
        else:
            raw = p["content"].encode("utf-8")
            target.write_bytes(raw)
        partitions_out[p["partition_id"]] = {
            "partition_id": p["partition_id"],
            "kind": p["kind"],
            "preload_tier": p["preload_tier"],
            "asset_rel_path": rel,
            "sha256": _sha256_bytes(raw),
            "depends_on": list(p.get("depends_on", [])),
            "exports": list(p.get("exports", [])),
        }

    handlers = project_spec.get("handlers", {})
    for hid, binding in handlers.items():
        part = partitions_out.get(binding["partition_id"])
        if part is None or binding["export_name"] not in part["exports"]:
            raise WebU2BuildError(
                "KWU2_MISSING_HANDLER",
                f"handler '{hid}' references missing partition/export '{binding}'",
            )

    build_id = project_spec.get("build_id", "bld-u2-001")
    state_schema_hash = project_spec.get("state_schema_hash", "schema-u2-v1")
    abi_version = int(project_spec.get("abi_bridge_version", 1))
    if abi_version != 1:
        raise WebU2BuildError("KWU2_ABI_MISMATCH", f"unsupported abi_bridge_version={abi_version}")

    manifest = {
        "schema": "kova-web-manifest.v1",
        "build_id": build_id,
        "profile_id": "web-portable-v1",
        "abi_bridge_version": abi_version,
        "state_schema_hash": state_schema_hash,
        "partitions": partitions_out,
        "handlers": handlers,
    }
    (out_dir / "assets" / "kova-web-manifest.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True),
        encoding="utf-8",
    )

    emitted_routes: dict[str, dict[str, Any]] = {}
    for route in project_spec["routes"]:
        rid = route["route_id"]
        mode = route["mode"]  # "ssg" | "ssr" | "spa"
        route_handlers = route.get("handler_ids", [])
        for rh in route_handlers:
            if rh not in handlers:
                raise WebU2BuildError("KWU2_MISSING_HANDLER", f"route '{rid}' references undeclared handler '{rh}'")

        raw_path = route["path"].strip("/")
        rel_html = "index.html" if raw_path == "" else f"{raw_path}/index.html"
        full_html = out_dir / rel_html
        full_html.parent.mkdir(parents=True, exist_ok=True)

        title = html.escape(route.get("title", rid))
        body_html = route.get("body_html", f"<main><h1>{title}</h1></main>")

        if mode == "ssg" and len(route_handlers) == 0:
            # Strict U2 rule: Pure static non-interactive SSG emits ZERO <script> tags!
            doc = f'<!doctype html><html lang="zh-CN" data-kova-mode="ssg-static"><head><meta charset="utf-8"><title>{title}</title></head><body>{body_html}</body></html>'
            emitted_kind = "ssg_zero_js"
        elif mode in ("ssg", "ssr"):
            boot_inline = (
                '<script type="module">'
                'import { bootKovaWebApp } from "/assets/kova-web-resume.mjs";'
                'const manifest = await (await fetch("/assets/kova-web-manifest.json")).json();'
                f'window.__kovaRuntime = await bootKovaWebApp({{ rootDocument: document, manifest, expectedBuildId: {json.dumps(build_id)}, expectedAbiVersion: 1, expectedStateSchemaHash: {json.dumps(state_schema_hash)}, loadJsChunk: (p) => import("/" + p), loadWasmBytes: async (p) => new Uint8Array(await (await fetch("/" + p)).arrayBuffer()) }});'
                "</script>"
            )
            doc = f'<!doctype html><html lang="zh-CN" data-kova-mode="{mode}-interactive"><head><meta charset="utf-8"><title>{title}</title></head><body>{body_html}{boot_inline}</body></html>'
            emitted_kind = f"{mode}_interactive"
        elif mode == "spa":
            diag = diagnose_spa_deeplink_hosting(route.get("hosting", {"spa_fallback_to_index_html": True}))
            if not diag["ok"]:
                raise WebU2BuildError(diag["code"], diag["remediation"])
            boot_spa = (
                '<div id="kova-spa-root" data-kova-spa="1"></div>'
                '<script type="module">'
                'import { bootKovaWebApp } from "/assets/kova-web-resume.mjs";'
                'const manifest = await (await fetch("/assets/kova-web-manifest.json")).json();'
                f'window.__kovaRuntime = await bootKovaWebApp({{ rootDocument: document, manifest, expectedBuildId: {json.dumps(build_id)}, expectedAbiVersion: 1, expectedStateSchemaHash: {json.dumps(state_schema_hash)}, loadJsChunk: (p) => import("/" + p), loadWasmBytes: async (p) => new Uint8Array(await (await fetch("/" + p)).arrayBuffer()) }});'
                "</script>"
            )
            doc = f'<!doctype html><html lang="zh-CN" data-kova-mode="spa-shell"><head><meta charset="utf-8"><title>{title}</title></head><body>{body_html}{boot_spa}</body></html>'
            emitted_kind = "spa_shell"
        else:
            raise WebU2BuildError("KWU2_UNKNOWN_MODE", f"unknown mode '{mode}'")

        full_html.write_text(doc, encoding="utf-8")
        emitted_routes[rid] = {"rel_html": rel_html, "kind": emitted_kind}

    return {"manifest": manifest, "routes": emitted_routes}

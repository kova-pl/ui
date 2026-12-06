#!/usr/bin/env python3
"""Deterministic pure-Kova SSG builder, incremental cache, and static hosting packager (KOV-709)."""

from __future__ import annotations

import hashlib
import html
import json
import os
import pathlib
import shutil


class SsgBuildError(Exception):
    def __init__(self, code: str, route_id: str, message: str) -> None:
        super().__init__(f"[{code}] {route_id}: {message}")
        self.code = code
        self.route_id = route_id


def _sha256_text(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def normalize_base_path(base_path: str) -> str:
    if not base_path.startswith("/"):
        raise SsgBuildError("KS2_004", "site", "base_path must start with '/'")
    cleaned = base_path.rstrip("/")
    return "" if cleaned == "" else cleaned


def build_ssg_site(site_cfg: dict, out_dir: pathlib.Path, receipt_cache_path: pathlib.Path | None = None) -> dict:
    prefix = normalize_base_path(site_cfg.get("base_path", "/"))
    fixed_epoch = site_cfg.get("fixed_epoch_iso", "")
    build_id = site_cfg["build_id"]

    prev_receipts: dict[str, dict] = {}
    if receipt_cache_path and receipt_cache_path.is_file():
        prev_receipts = json.loads(receipt_cache_path.read_text(encoding="utf-8")).get("pages", {})

    staging = out_dir.parent / (out_dir.name + ".staging")
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True, exist_ok=True)

    seen_paths: set[str] = set()
    page_receipts: dict[str, dict] = {}
    rebuilt_count = 0
    reused_count = 0

    css_text = ":root{font-family:system-ui,sans-serif}main{max-width:60rem;margin:0 auto;padding:16px}"
    css_hash = _sha256_text(css_text)[:12]
    css_rel = f"assets/kova-{css_hash}.css"
    (staging / "assets").mkdir(parents=True, exist_ok=True)
    (staging / css_rel).write_text(css_text, encoding="utf-8")

    # Sort routes deterministically so map/directory iteration order never changes output
    ordered_routes = sorted(site_cfg["routes"], key=lambda r: (r.get("locale", "zh-CN"), r["path"], r["route_id"]))
    for route in ordered_routes:
        rid = route["route_id"]
        if route.get("contains_private_request_value"):
            raise SsgBuildError("KS2_001", rid, "request-private value forbidden in public SSG snapshot")
        if route.get("uses_unpinned_clock_or_random") and not fixed_epoch:
            raise SsgBuildError("KS2_002", rid, "unpinned clock/random forbidden in SSG without fixed_epoch_iso")

        locale = route.get("locale", "zh-CN")
        raw_path = route["path"].strip("/")
        locale_prefix = "" if locale == site_cfg.get("default_locale", "zh-CN") else f"{locale}/"
        rel_html = f"{locale_prefix}index.html" if raw_path == "" else f"{locale_prefix}{raw_path}/index.html"
        if rel_html in seen_paths:
            raise SsgBuildError("KS2_003", rid, f"duplicate normalized output path {rel_html}")
        seen_paths.add(rel_html)

        input_fingerprint = _sha256_text(
            json.dumps(
                {
                    "prefix": prefix,
                    "build_id": build_id,
                    "fixed_epoch": fixed_epoch,
                    "locale": locale,
                    "route_id": rid,
                    "title": route["title"],
                    "body": route["body_html_text"],
                    "links": route.get("links", []),
                    "data_snapshot": route.get("data_snapshot", {}),
                    "css_hash": css_hash,
                },
                sort_keys=True,
                ensure_ascii=False,
            )
        )

        existing_file = out_dir / rel_html
        prev = prev_receipts.get(rel_html)
        if prev and prev["input_digest"] == input_fingerprint and existing_file.is_file():
            target = staging / rel_html
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(existing_file, target)
            artifact_sha = _sha256_text(target.read_text(encoding="utf-8"))
            page_receipts[rel_html] = {
                "route_id": rid,
                "input_digest": input_fingerprint,
                "artifact_sha256": artifact_sha,
                "rebuilt": False,
            }
            reused_count += 1
            continue

        nav_links = "".join(
            f'<a href="{html.escape(prefix + lnk["href"], quote=True)}">{html.escape(lnk["label"])}</a>'
            for lnk in route.get("links", [])
        )
        snap_json = json.dumps(route.get("data_snapshot", {}), sort_keys=True, ensure_ascii=False)
        doc = (
            f'<!doctype html><html lang="{html.escape(locale, quote=True)}"><head><meta charset="utf-8">'
            f"<title>{html.escape(route['title'])}</title>"
            f'<link rel="stylesheet" href="{html.escape(prefix + "/" + css_rel, quote=True)}"></head>'
            f'<body><nav aria-label="导航">{nav_links}</nav>'
            f'<main data-kova-id="{html.escape(rid, quote=True)}" data-build-epoch="{html.escape(fixed_epoch, quote=True)}">'
            f"<h1>{html.escape(route['title'])}</h1><p>{html.escape(route['body_html_text'])}</p>"
            f'<script type="application/json" id="__KOVA_SSG_DATA__">{snap_json}</script>'
            "</main></body></html>\n"
        )
        target = staging / rel_html
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(doc, encoding="utf-8")
        page_receipts[rel_html] = {
            "route_id": rid,
            "input_digest": input_fingerprint,
            "artifact_sha256": _sha256_text(doc),
            "rebuilt": True,
        }
        rebuilt_count += 1

    # Emit deterministic 404.html, SPA fallback 200.html (if configured), and _redirects
    not_found_html = (
        f'<!doctype html><html lang="zh-CN"><head><meta charset="utf-8"><title>404 Not Found</title>'
        f'<link rel="stylesheet" href="{html.escape(prefix + "/" + css_rel, quote=True)}"></head>'
        '<body><main data-kova-id="route.system.404"><h1>404 页面未找到</h1></main></body></html>\n'
    )
    (staging / "404.html").write_text(not_found_html, encoding="utf-8")

    redirect_lines = []
    for rule in sorted(site_cfg.get("redirects", []), key=lambda x: x["from_path"]):
        redirect_lines.append(f"{prefix}{rule['from_path']} {prefix}{rule['to_path']} {rule.get('status_code', 308)}")
    if site_cfg.get("spa_deep_link_prefix"):
        spa_pref = site_cfg["spa_deep_link_prefix"].rstrip("/")
        spa_shell = (
            f'<!doctype html><html lang="zh-CN"><head><meta charset="utf-8"><title>SPA Fallback</title></head>'
            f'<body><div id="app" data-kova-spa-prefix="{html.escape(prefix + spa_pref, quote=True)}"></div></body></html>\n'
        )
        (staging / "200.html").write_text(spa_shell, encoding="utf-8")
        redirect_lines.append(f"{prefix}{spa_pref}/* {prefix}/200.html 200")
    (staging / "_redirects").write_text("\n".join(redirect_lines) + ("\n" if redirect_lines else ""), encoding="utf-8")

    manifest = {
        "schema_version": "kova-ssg-manifest.v1",
        "build_id": build_id,
        "base_path": prefix or "/",
        "fixed_epoch_iso": fixed_epoch,
        "css_asset": css_rel,
        "pages": dict(sorted(page_receipts.items())),
        "stats": {"rebuilt": rebuilt_count, "reused": reused_count},
    }
    (staging / "ssg-manifest.v1.json").write_text(
        json.dumps(manifest, indent=2, sort_keys=True, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )

    # Normalize mtimes to deterministic epoch (0) and atomically swap output dir
    for root_p, dirs, files in os.walk(staging):
        for name in [*dirs, *files]:
            os.utime(os.path.join(root_p, name), (0, 0))
    if out_dir.exists():
        shutil.rmtree(out_dir)
    staging.rename(out_dir)

    if receipt_cache_path:
        receipt_cache_path.parent.mkdir(parents=True, exist_ok=True)
        receipt_cache_path.write_text(
            json.dumps(manifest, indent=2, sort_keys=True, ensure_ascii=False) + "\n",
            encoding="utf-8",
        )
    return manifest

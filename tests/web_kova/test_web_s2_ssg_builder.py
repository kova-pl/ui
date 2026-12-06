import functools
import hashlib
import http.server
import pathlib
import re
import sys
import tempfile
import threading
import unittest
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "kova_web"))
import kova_web_ssg as ssg  # noqa: E402


def dir_digest(directory: pathlib.Path) -> str:
    h = hashlib.sha256()
    for p in sorted(directory.rglob("*")):
        if p.is_file():
            rel = p.relative_to(directory).as_posix()
            # Exclude stats.rebuilt/reused counter when comparing clean vs incremental artifact bytes
            if rel == "ssg-manifest.v1.json":
                continue
            h.update(rel.encode("utf-8"))
            h.update(p.read_bytes())
    return h.hexdigest()


class TestWebS2SsgBuilder(unittest.TestCase):
    def test_kova_hygiene(self) -> None:
        for name in ("ssg_builder.kova", "ssg_incremental.kova"):
            txt = (ROOT / "x/ui/web" / name).read_text(encoding="utf-8")
            for pat in (r"\+\+", r"\borelse\b", r"\bcatch\s*\|", r"::", r"\bgen\b"):
                self.assertIsNone(re.search(pat, txt))

    def test_clean_incremental_equivalence_static_http_and_private_rejection(self) -> None:
        base_cfg = {
            "base_path": "/docs/v1",
            "default_locale": "zh-CN",
            "build_id": "b20261206-ssg",
            "fixed_epoch_iso": "2026-12-06T00:00:00Z",
            "spa_deep_link_prefix": "/studio",
            "redirects": [{"from_path": "/legacy", "to_path": "/guide/intro", "status_code": 308}],
            "routes": [
                {
                    "route_id": "route.guide.intro",
                    "path": "/guide/intro",
                    "locale": "zh-CN",
                    "title": "快速开始",
                    "body_html_text": "零 JS 纯静态正文内容",
                    "links": [{"href": "/en-US/guide/intro", "label": "English"}],
                    "data_snapshot": {"version": 1},
                },
                {
                    "route_id": "route.guide.intro",
                    "path": "/guide/intro",
                    "locale": "en-US",
                    "title": "Getting Started",
                    "body_html_text": "Zero-JS static article body",
                    "links": [{"href": "/guide/intro", "label": "中文"}],
                    "data_snapshot": {"version": 1},
                },
            ],
        }

        with tempfile.TemporaryDirectory(prefix="kova-s2-") as tmp:
            tpath = pathlib.Path(tmp)
            out_a = tpath / "dist_a"
            receipt_a = tpath / "receipt_a.json"
            m1 = ssg.build_ssg_site(base_cfg, out_a, receipt_a)
            self.assertEqual(m1["stats"], {"rebuilt": 2, "reused": 0})

            # No-op incremental rebuild reuses 100% of pages and yields identical byte digest
            m2 = ssg.build_ssg_site(base_cfg, out_a, receipt_a)
            self.assertEqual(m2["stats"], {"rebuilt": 0, "reused": 2})

            # Mutate only en-US data_snapshot -> rebuilds 1 route, reuses 1, matches fresh clean build!
            updated_cfg = {**base_cfg, "routes": [dict(base_cfg["routes"][0]), {**base_cfg["routes"][1], "data_snapshot": {"version": 2}}]}
            m3 = ssg.build_ssg_site(updated_cfg, out_a, receipt_a)
            self.assertEqual(m3["stats"], {"rebuilt": 1, "reused": 1})

            out_clean = tpath / "dist_clean"
            ssg.build_ssg_site(updated_cfg, out_clean, None)
            self.assertEqual(dir_digest(out_a), dir_digest(out_clean))

            # Serve from plain stdlib SimpleHTTPRequestHandler (pure static S3-like host, zero SSR/Wasm)
            handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=str(out_clean))
            with http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler) as srv:
                port = srv.server_address[1]
                th = threading.Thread(target=srv.serve_forever, daemon=True)
                th.start()
                try:
                    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
                    with opener.open(f"http://127.0.0.1:{port}/guide/intro/index.html", timeout=5) as r:
                        body = r.read().decode("utf-8")
                    self.assertIn("零 JS 纯静态正文内容", body)
                    self.assertIn('href="/docs/v1/en-US/guide/intro"', body)
                    self.assertNotIn("<script src=", body)
                finally:
                    srv.shutdown()

            # Private request input must fail closed with KS2_001
            bad_cfg = {
                **base_cfg,
                "routes": [{**base_cfg["routes"][0], "contains_private_request_value": True}],
            }
            with self.assertRaises(ssg.SsgBuildError) as ctx:
                ssg.build_ssg_site(bad_cfg, tpath / "bad_dist")
            self.assertEqual(ctx.exception.code, "KS2_001")


if __name__ == "__main__":
    unittest.main()

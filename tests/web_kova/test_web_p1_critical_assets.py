import pathlib
import re
import sys
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "kova_web"))
import kova_web_assets as assets  # noqa: E402


class TestWebP1CriticalAssets(unittest.TestCase):
    def test_kova_hygiene(self) -> None:
        txt = (ROOT / "x/ui/web/critical_assets.kova").read_text(encoding="utf-8")
        for pat in (r"\+\+", r"\borelse\b", r"\bcatch\s*\|", r"::", r"\bgen\b"):
            self.assertIsNone(re.search(pat, txt))

    def test_critical_css_lcp_discovery_font_metrics_and_waterfall(self) -> None:
        spec = {
            "mode": "spa",
            "above_fold_selectors": ["main", ".hero-card"],
            "stylesheet_rules": [
                ("main", "max-width:64rem;margin:0 auto"),
                (".hero-card", "padding:24px;border-radius:12px"),
                (".below-fold-footer", "margin-top:80px;color:#526078"),
                (".modal-drawer", "position:fixed;inset:0"),
            ],
            "fonts": [
                {
                    "family_name": "KovaSans",
                    "woff2_subset_url": "/fonts/kova-sans-latin.woff2",
                    "size_adjust_pct": 101,
                    "ascent_override_pct": 92,
                    "descent_override_pct": 24,
                }
            ],
            "images": [
                {
                    "asset_id": "hero-lcp",
                    "src": "/img/hero-800.webp",
                    "srcset": "/img/hero-400.webp 400w, /img/hero-800.webp 800w",
                    "sizes": "(max-width: 768px) 100vw, 800px",
                    "width": 800,
                    "height": 450,
                    "is_above_fold_lcp": True,
                    "alt": "首屏主视觉",
                },
                {
                    "asset_id": "gallery-2",
                    "src": "/img/g2.webp",
                    "width": 400,
                    "height": 300,
                    "is_above_fold_lcp": False,
                    "alt": "次屏图",
                },
            ],
            "idle_prefetch_budget_gzip_bytes": 16384,
            "prefetch_candidates": [
                {"chunk_id": "chk_route_settings", "gzip_bytes": 9200},
                {"chunk_id": "chk_heavy_chart_wasm", "gzip_bytes": 28000},
            ],
        }
        out = assets.compile_route_critical_assets(spec)
        self.assertIn('<link rel="preload" as="image" href="/img/hero-800.webp" fetchpriority="high">', out["html"])
        self.assertIn('id="hero-lcp"', out["html"])
        self.assertIn('aspect-ratio:800/450', out["html"])
        self.assertIn('id="gallery-2"', out["html"])
        self.assertIn('loading="lazy"', out["html"])
        self.assertIn("ascent-override:92%", out["html"])
        self.assertNotIn(".modal-drawer", out["html"])
        self.assertEqual(out["accepted_idle_prefetch"], ["chk_route_settings"])
        self.assertLess(
            out["throttled_waterfall"]["after_lcp_ms"],
            out["throttled_waterfall"]["before_lcp_ms"],
        )

        dup = assets.compute_multipage_css_duplication_report([out, out, out])
        self.assertEqual(dup["page_count"], 3)
        self.assertGreaterEqual(dup["sum_inlined_critical_gzip_bytes"], 0)

        # Reject lazy on above-the-fold LCP image
        bad_lazy = {
            **spec,
            "images": [{**spec["images"][0], "requested_lazy": True}],
        }
        with self.assertRaises(assets.AssetPlanError) as ctx:
            assets.compile_route_critical_assets(bad_lazy)
        self.assertEqual(ctx.exception.code, "KP1_001")


if __name__ == "__main__":
    unittest.main()

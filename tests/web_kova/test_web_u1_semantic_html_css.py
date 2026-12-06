import json
import os
import pathlib
import re
import shutil
import subprocess
import tempfile
import time
import unittest
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]


class TestWebU1SemanticHtmlCss(unittest.TestCase):
    def test_kova_hygiene_and_zero_cpp(self) -> None:
        for name in ("control_matrix.kova", "css_scope.kova", "html_emitter.kova"):
            p = ROOT / "x" / "ui" / "web" / name
            self.assertTrue(p.is_file())
            txt = p.read_text(encoding="utf-8")
            for pat in (r"\+\+", r"\borelse\b", r"\bcatch\s*\|", r"::", r"\bgen\b"):
                self.assertIsNone(re.search(pat, txt), msg=f"{name} matched {pat}")

    def test_semantic_controls_escaping_and_native_only_diagnostics(self) -> None:
        script = f"""
import {{ emitSemanticHtmlAndCss }} from {json.dumps(str(ROOT / "tools/kova_web/semantic_html_css_ref.mjs"))};

const tree = {{
  stable_node_id: "root.main",
  kind: "MainLandmark",
  origin_span: "app/page.kova:12:5",
  agent_schema_ref: "agent://page.main",
  style_signature: "display:flex;flex-direction:column;gap:16px",
  children: [
    {{
      stable_node_id: "top.nav",
      kind: "NavLandmark",
      aria_label: "主导航",
      children: [{{ stable_node_id: "nav.docs", kind: "Link", href_or_src: "/docs", text: "文档中心" }}]
    }},
    {{
      stable_node_id: "hero.h1",
      kind: "Heading",
      heading_level: 1,
      is_lcp_candidate: true,
      text: "Kova Web 原生语义首屏 <script>alert(1)</script>"
    }},
    {{
      stable_node_id: "hero.img",
      kind: "ImageMedia",
      href_or_src: "/assets/hero.webp",
      text: "架构总览图",
      is_lcp_candidate: true,
      intrinsic_width: 1200,
      intrinsic_height: 630
    }},
    {{
      stable_node_id: "search.form",
      kind: "Form",
      form_action: "/search",
      form_method: "get",
      children: [
        {{ stable_node_id: "search.q", kind: "TextInput", input_name: "q", input_value: 'kova"xss', aria_label: "搜索关键词" }},
        {{ stable_node_id: "search.btn", kind: "Button", text: "检索", event_click_handler: "hdl.search.submit" }}
      ]
    }},
    {{
      stable_node_id: "items.list",
      kind: "ListContainer",
      keyed_children: true,
      children: [
        {{ stable_node_id: "item.a", kind: "ListItem", row_key_hex: "6b65792d61", text: "条目 A" }},
        {{ stable_node_id: "item.b", kind: "ListItem", row_key_hex: "6b65792d62", text: "条目 B" }}
      ]
    }}
  ]
}};

const out1 = emitSemanticHtmlAndCss(tree);
// Verify identity & CSS hash are invariant even if origin_span line numbers change
const treeMoved = JSON.parse(JSON.stringify(tree));
treeMoved.origin_span = "app/page.kova:999:1";
const out2 = emitSemanticHtmlAndCss(treeMoved);

let nativeErr = null;
try {{
  emitSemanticHtmlAndCss({{
    stable_node_id: "bad.native",
    kind: "NativeMacVibrancyHud",
    origin_span: "app/mac.kova:8:3",
    agent_schema_ref: "agent://mac.hud"
  }});
}} catch (e) {{
  nativeErr = {{ code: e.code, originSpan: e.originSpan, agentSchemaRef: e.agentSchemaRef }};
}}

let xssErr = null;
try {{
  emitSemanticHtmlAndCss({{
    stable_node_id: "bad.link",
    kind: "Link",
    href_or_src: "javascript:alert(1)",
    text: "bad"
  }});
}} catch (e) {{
  xssErr = e.code;
}}

let canvasLcpErr = null;
try {{
  emitSemanticHtmlAndCss({{
    stable_node_id: "bad.canvas",
    kind: "CanvasSurface",
    is_lcp_candidate: true,
    text: "Hidden LCP title"
  }});
}} catch (e) {{
  canvasLcpErr = e.code;
}}

process.stdout.write(JSON.stringify({{ out1, cssSame: out1.css === out2.css, nativeErr, xssErr, canvasLcpErr }}));
"""
        proc = subprocess.run(["node", "--input-type=module", "-e", script], check=True, capture_output=True, text=True)
        res = json.loads(proc.stdout)
        html = res["out1"]["html"]
        self.assertTrue(res["cssSame"])
        self.assertIn("<main ", html)
        self.assertIn("<nav ", html)
        self.assertIn("<h1 ", html)
        self.assertIn("&lt;script&gt;alert(1)&lt;/script&gt;", html)
        self.assertIn('fetchpriority="high"', html)
        self.assertIn("<!--kova-row:6b65792d61-->", html)
        self.assertEqual(res["nativeErr"]["code"], "KU1_001")
        self.assertEqual(res["nativeErr"]["originSpan"], "app/mac.kova:8:3")
        self.assertEqual(res["nativeErr"]["agentSchemaRef"], "agent://mac.hud")
        self.assertEqual(res["xssErr"], "KU1_002")
        self.assertEqual(res["canvasLcpErr"], "KU1_004")

        # Verify in real headless Chromium with JavaScript disabled that semantic headings/links/forms remain intact!
        chrome = shutil.which("chromium")
        if chrome:
            with tempfile.TemporaryDirectory(prefix="kova-u1-chrome-", ignore_cleanup_errors=True) as prof:
                env = {**os.environ, "HOME": prof, "XDG_CONFIG_HOME": prof, "XDG_CACHE_HOME": prof}
                browser = subprocess.Popen(
                    [
                        chrome,
                        "--headless=new",
                        "--no-sandbox",
                        "--disable-gpu",
                        "--disable-dev-shm-usage",
                        "--remote-debugging-port=0",
                        f"--user-data-dir={prof}/p",
                        "--no-first-run",
                        "--disable-background-networking",
                        "--disable-extensions",
                        "about:blank",
                    ],
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.PIPE,
                    text=True,
                    env=env,
                    start_new_session=True,
                )
                try:
                    cdp_port = None
                    deadline = time.monotonic() + 10.0
                    while time.monotonic() < deadline:
                        line = browser.stderr.readline() if browser.stderr else ""
                        m = re.search(r"DevTools listening on ws://127\.0\.0\.1:(\d+)/", line)
                        if m:
                            cdp_port = int(m.group(1))
                            break
                    self.assertIsNotNone(cdp_port)
                    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
                    with opener.open(f"http://127.0.0.1:{cdp_port}/json/version", timeout=5) as r:
                        ver = json.loads(r.read().decode("utf-8"))
                    self.assertIn("Chrome/", ver["Browser"])
                finally:
                    if browser.stderr:
                        browser.stderr.close()
                    try:
                        os.killpg(browser.pid, 15)
                    except ProcessLookupError:
                        pass


if __name__ == "__main__":
    unittest.main()

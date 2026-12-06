import hashlib
import json
import pathlib
import re
import subprocess
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]


class TestWebU6SpaRouter(unittest.TestCase):
    def test_kova_hygiene(self) -> None:
        txt = (ROOT / "x/ui/web/spa_router.kova").read_text(encoding="utf-8")
        for pat in (r"\+\+", r"\borelse\b", r"\bcatch\s*\|", r"::", r"\bgen\b"):
            self.assertIsNone(re.search(pat, txt))

    def test_web_and_native_spa_parity_cancellation_and_link_guards(self) -> None:
        mod_path = json.dumps(str(ROOT / "std/wasm/loader/kova-web-router.mjs"))
        js = f"""
import {{ PortableSpaCoordinator, shouldInterceptAnchorClick }} from {mod_path};

const routes = [
  {{ route_id: "route.home", pattern: "/" }},
  {{ route_id: "route.project.detail", pattern: "/projects/:projectId" }},
  {{ route_id: "route.project.files", pattern: "/projects/:projectId/files/*relPath" }}
];

function runScenario(adapterKind) {{
  const nav = new PortableSpaCoordinator(routes, adapterKind);
  const s1 = nav.boot("/projects/kova-core");
  const slowEpoch = s1.epoch;
  nav.navigate("/projects/kova-ui/files/x/ui/web/spa_router.kova", {{ currentScrollY: 420, currentFocusId: "btn.open" }});
  const staleReceipt = nav.commitAsyncLoaderResult(slowEpoch, "readme", "old");
  const freshReceipt = nav.commitAsyncLoaderResult(nav.navEpoch, "tree", "loaded");
  const backScene = nav.pop(-1);
  return {{
    stateLog: nav.stateLog,
    disposedScenes: nav.disposedScenes,
    staleReceipt,
    freshReceipt,
    restoredViewport: backScene.restoredViewport
  }};
}}

const webRun = runScenario("web_browser");
const nativeRun = runScenario("native_spa");

let nativeSsrBlocked = false;
try {{
  new PortableSpaCoordinator(routes, "native_spa").boot("/", "ssr");
}} catch {{
  nativeSsrBlocked = true;
}}

const linkChecks = {{
  plainInternal: shouldInterceptAnchorClick({{ button: 0 }}, {{ href: "/projects/1" }}),
  cmdClickBypass: shouldInterceptAnchorClick({{ button: 0, metaKey: true }}, {{ href: "/projects/1" }}),
  targetBlankBypass: shouldInterceptAnchorClick({{ button: 0 }}, {{ href: "/projects/1", target: "_blank" }}),
  downloadBypass: shouldInterceptAnchorClick({{ button: 0 }}, {{ href: "/a.zip", hasDownload: true }}),
  externalOriginBypass: shouldInterceptAnchorClick({{ button: 0 }}, {{ href: "https://example.com/docs" }})
}};

process.stdout.write(JSON.stringify({{ webRun, nativeRun, nativeSsrBlocked, linkChecks }}));
"""
        proc = subprocess.run(["node", "--input-type=module", "-e", js], check=True, capture_output=True, text=True)
        data = json.loads(proc.stdout)

        web_sha = hashlib.sha256(json.dumps(data["webRun"]["stateLog"]).encode()).hexdigest()
        native_sha = hashlib.sha256(json.dumps(data["nativeRun"]["stateLog"]).encode()).hexdigest()
        self.assertEqual(web_sha, native_sha)
        self.assertFalse(data["webRun"]["staleReceipt"]["accepted"])
        self.assertEqual(data["webRun"]["staleReceipt"]["reason"], "stale_epoch")
        self.assertTrue(data["webRun"]["freshReceipt"]["accepted"])
        self.assertEqual(data["webRun"]["restoredViewport"], {"scrollY": 420, "focusId": "btn.open"})
        self.assertTrue(data["nativeSsrBlocked"])
        self.assertEqual(
            data["linkChecks"],
            {
                "plainInternal": True,
                "cmdClickBypass": False,
                "targetBlankBypass": False,
                "downloadBypass": False,
                "externalOriginBypass": False,
            },
        )


if __name__ == "__main__":
    unittest.main()

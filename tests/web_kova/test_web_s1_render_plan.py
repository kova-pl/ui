import pathlib
import subprocess
import sys
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "contracts" / "web-render-plan"))
import verify as s1_verify  # noqa: E402


class TestWebS1RenderPlan(unittest.TestCase):
    def test_s1_verifier_cli(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(ROOT / "contracts" / "web-render-plan" / "verify.py")],
            check=True,
            capture_output=True,
            text=True,
        )
        self.assertIn("OK: verified 4 canonical RoutePlans", proc.stdout)

    def test_native_ssr_server_host_allowed_for_web_browser_only(self) -> None:
        ok, code = s1_verify.validate_plan(
            {
                "route_id": "route.docs",
                "mode": "ssr",
                "client_host": "web_browser",
                "server_exec_host": "native_ssr_worker",
                "adapter": "dynamic_ssr_server",
                "build_id": "b1",
                "state_schema_hash": "sha256:" + "a" * 64,
                "view_template_id": "vtpl_docs",
                "cache": {"visibility": "public_stale_while_revalidate"},
                "boundaries": [],
            }
        )
        self.assertTrue(ok)
        self.assertIsNone(code)


if __name__ == "__main__":
    unittest.main()

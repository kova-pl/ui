import contextlib
import importlib.util
import io
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


SCRIPT = Path(__file__).resolve().parents[1] / "scripts/audit_ui_boundaries.py"
spec = importlib.util.spec_from_file_location("audit_ui_boundaries", SCRIPT)
audit = importlib.util.module_from_spec(spec)
spec.loader.exec_module(audit)


class BoundaryAuditTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.repo = Path(self.directory.name)

    def write(self, layer, content, name="nested/example.kova"):
        path = self.repo / "x" / layer / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")

    def run_audit(self):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = audit.audit(self.repo)
        return status, out.getvalue(), err.getvalue()

    def test_all_forbidden_edges_and_locations(self):
        forbidden = {
            "pal": ("infra", "ui", "app", "dev", "tooling"),
            "infra": ("ui", "dev", "tooling"),
            "app": ("ui", "dev", "tooling"),
        }
        for layer, targets in forbidden.items():
            self.write(layer, "".join(f"import x.{target}.module.{{Thing}}\n" for target in targets))
        status, out, err = self.run_audit()
        self.assertEqual(status, 1)
        self.assertIn("11 violation(s)", out)
        for layer, targets in forbidden.items():
            for line, target in enumerate(targets, 1):
                self.assertIn(f"x/{layer}/nested/example.kova:{line}: x/{layer} cannot import x.{target}.module", err)

    def test_allowed_edges_and_identifier_boundaries(self):
        for layer in ("pal", "infra", "app"):
            self.write(layer, "import std.ui.{Thing}\nimport x.pal.sys.{Thing}\n"
                       "import x.uikit.{Thing}\nimport x.developer.{Thing}\n"
                       "import x.tooling_extra.{Thing}\n")
        self.write("infra", "import x.app.scope.{Thing}\nimport x.infra.render.{Thing}\n", "allowed.kova")
        self.write("app", "import x.infra.render.{Thing}\nimport x.app.scope.{Thing}\n", "allowed.kova")
        self.write("ui", "import x.dev.foo.{Thing}\n")
        self.assertEqual(self.run_audit(), (0, "UI boundary audit: 0 violation(s)\n", ""))

    def test_comments_literals_multiline_and_grouped_imports(self):
        self.write("pal", '''// import x.ui.fake
/* import x.app.fake /* nested */ import x.dev.fake */
let text = "import x.tooling.fake"
let template = f"{call(\"import x.ui.fake\")}"
import /* comment */ x .
  ui . effects.{io}
import x.{pal, /* comment */ infra, app}
import x.{pal as ui}
''')
        status, out, err = self.run_audit()
        self.assertEqual(status, 1)
        self.assertIn("1 violation(s)", out)
        self.assertIn("example.kova:5: x/pal cannot import x.ui.effects", err)
        self.assertNotIn("example.kova:7:", err)
        self.assertNotIn("example.kova:8:", err)

    def test_root_selective_members_are_not_packages(self):
        for layer in ("pal", "infra", "app"):
            self.write(layer, "import x.{ui, dev as tooling, infra, app}\n"
                       "import x.ui.{pal, Thing as app}\n")
        status, out, err = self.run_audit()
        self.assertEqual(status, 1)
        self.assertIn("3 violation(s)", out)
        for layer in ("pal", "infra", "app"):
            self.assertIn(f"x/{layer}/nested/example.kova:2: x/{layer} cannot import x.ui", err)
            self.assertNotIn(f"x/{layer}/nested/example.kova:1:", err)

    def test_cli_exit_status_and_repository_relative_location(self):
        script = self.repo / "scripts" / SCRIPT.name
        script.parent.mkdir()
        script.write_bytes(SCRIPT.read_bytes())
        self.write("app", "import x.ui\n")
        result = subprocess.run([sys.executable, str(script)], cwd="/", text=True, capture_output=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("x/app/nested/example.kova:1", result.stderr)


if __name__ == "__main__":
    unittest.main()

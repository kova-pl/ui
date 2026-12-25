#!/usr/bin/env python3
"""Unit tests for the 5-package workspace DAG partition and safety/capability ratchet."""

from __future__ import annotations

import json
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

SCRIPTS_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPTS_DIR.parent
sys.path.insert(0, str(SCRIPTS_DIR))

import check_ui_layer_boundaries as boundaries  # noqa: E402
import check_ui_safety_ratchet as ratchet  # noqa: E402


def write_file(root: Path, rel: str, content: str) -> None:
    p = root / rel
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(content, encoding="utf-8")


def build_minimal_workspace(root: Path) -> Path:
    """Create a self-contained valid 5-package workspace fixture."""
    specs = [
        ("ui-pal", "ui_pal", 0, [], "x/pal/base.kova", "x.pal.base", "pub fn pal_id() -> i64 { return 0 }\n"),
        ("app-sdk", "app_sdk", 1, [("ui_pal", "../ui-pal")], "x/app/core.kova", "x.app.core", "import x.pal.base\npub fn app_id() -> i64 { return 1 }\n"),
        ("ui-core", "ui_core", 2, [("ui_pal", "../ui-pal"), ("app_sdk", "../app-sdk")], "x/ui/core.kova", "x.ui.core", "import x.app.core\npub fn core_id() -> i64 { return 2 }\n"),
        ("ui-kit", "ui_kit", 3, [("ui_pal", "../ui-pal"), ("app_sdk", "../app-sdk"), ("ui_core", "../ui-core")], "x/ui/kit/btn.kova", "x.ui.kit.btn", "import x.ui.core\npub fn kit_id() -> i64 { return 3 }\n"),
        ("ui-dev", "ui_dev", 4, [("ui_pal", "../ui-pal"), ("app_sdk", "../app-sdk"), ("ui_core", "../ui-core"), ("ui_kit", "../ui-kit")], "x/dev/srv.kova", "x.dev.srv", "import x.ui.kit.btn\npub fn dev_id() -> i64 { return 4 }\n"),
    ]
    for pkg_dir, mod_name, rank, deps, x_path, x_pkg, body in specs:
        write_file(root, x_path, f"package {x_pkg}\n{body}")
        if not deps:
            deps_str = "deps: .{},"
        else:
            dep_lines = "\n".join(f'        {d}: .{{ path: "{p}" }},' for d, p in deps)
            deps_str = f"deps: .{{\n{dep_lines}\n    }},"
        write_file(
            root,
            f"packages/{pkg_dir}/mod.kova",
            f'Mod {{\n'
            f'    name: "{mod_name}",\n'
            f'    version: "0.5.0",\n'
            f'    kova: "0.5.0",\n'
            f'    {deps_str}\n'
            f'    paths: ["mod.kova", "src/lib.kova", "{x_path}"],\n'
            f'    capabilities: [],\n'
            f'}}\n',
        )
        write_file(
            root,
            f"packages/{pkg_dir}/src/lib.kova",
            f"package {mod_name}\n"
            f"import {x_pkg}\n"
            f"pub const OWNED_FILE_COUNT: i64 = 1\n"
            f"pub const OWNED_MODULE_COUNT: i64 = 1\n",
        )
    ratchet_cfg = {
        "schema_version": 1,
        "forbidden_capabilities_by_package": {
            "ui-pal": ["ffi", "proc", "unsafe"],
            "app-sdk": ["ffi", "proc", "unsafe"],
            "ui-core": ["ffi", "proc", "unsafe"],
            "ui-kit": ["ffi", "proc", "unsafe"],
            "ui-dev": ["ffi", "proc", "unsafe"],
        },
        "totals": {
            "x_unsafe_cell_max": 0,
            "non_pal_unsafe_max": 0,
            "x_unsafe_max": 0,
            "x_extern_max": 0,
        },
        "packages": {
            pkg: {"unsafe_max": 0, "unsafe_cell_max": 0, "extern_max": 0}
            for pkg in ("ui-pal", "app-sdk", "ui-core", "ui-kit", "ui-dev")
        },
        "file_caps": {},
    }
    ratchet_path = root / "scripts" / "ui_safety_ratchet.json"
    write_file(root, "scripts/ui_safety_ratchet.json", json.dumps(ratchet_cfg, indent=2))
    return ratchet_path


class WorkspaceDagAndRatchetTests(unittest.TestCase):
    def test_real_repo_passes_both_gates(self) -> None:
        self.assertEqual(boundaries.audit(REPO_ROOT), 0)
        self.assertEqual(
            ratchet.audit(REPO_ROOT, REPO_ROOT / "scripts/ui_safety_ratchet.json", strict=True, emit_json=False),
            0,
        )

    def test_minimal_workspace_passes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rp = build_minimal_workspace(root)
            self.assertEqual(boundaries.audit(root), 0)
            self.assertEqual(ratchet.audit(root, rp, strict=True, emit_json=False), 0)

    def test_orphan_file_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_minimal_workspace(root)
            write_file(root, "x/ui/orphan.kova", "package x.ui.orphan\n")
            self.assertEqual(boundaries.audit(root), 1)

    def test_dead_path_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_minimal_workspace(root)
            p = root / "packages/ui-kit/mod.kova"
            p.write_text(
                p.read_text(encoding="utf-8").replace(
                    '"x/ui/kit/btn.kova"', '"x/ui/kit/btn.kova", "x/ui/kit/deleted.kova"'
                ),
                encoding="utf-8",
            )
            self.assertEqual(boundaries.audit(root), 1)

    def test_duplicate_ownership_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_minimal_workspace(root)
            p = root / "packages/ui-kit/mod.kova"
            p.write_text(
                p.read_text(encoding="utf-8").replace(
                    '"x/ui/kit/btn.kova"', '"x/ui/kit/btn.kova", "x/ui/core.kova"'
                ),
                encoding="utf-8",
            )
            self.assertEqual(boundaries.audit(root), 1)

    def test_backward_manifest_dag_edge_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_minimal_workspace(root)
            p = root / "packages/ui-core/mod.kova"
            p.write_text(
                p.read_text(encoding="utf-8").replace(
                    'app_sdk: .{ path: "../app-sdk" },',
                    'app_sdk: .{ path: "../app-sdk" },\n        ui_kit: .{ path: "../ui-kit" },',
                ),
                encoding="utf-8",
            )
            self.assertEqual(boundaries.audit(root), 1)

    def test_backward_source_import_across_packages_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_minimal_workspace(root)
            p = root / "x/ui/core.kova"
            p.write_text(p.read_text(encoding="utf-8") + "import x.ui.kit.btn\n", encoding="utf-8")
            self.assertEqual(boundaries.audit(root), 1)

    def test_missing_lib_import_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_minimal_workspace(root)
            p = root / "packages/ui-core/src/lib.kova"
            p.write_text(p.read_text(encoding="utf-8").replace("import x.ui.core\n", ""), encoding="utf-8")
            self.assertEqual(boundaries.audit(root), 1)

    def test_forbidden_capability_in_manifest_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rp = build_minimal_workspace(root)
            p = root / "packages/ui-kit/mod.kova"
            p.write_text(p.read_text(encoding="utf-8").replace("capabilities: []", "capabilities: [.ffi]"), encoding="utf-8")
            self.assertEqual(ratchet.audit(root, rp, strict=True, emit_json=False), 1)

    def test_extern_in_app_sdk_or_ui_kit_is_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rp = build_minimal_workspace(root)
            p = root / "x/ui/kit/btn.kova"
            p.write_text(
                p.read_text(encoding="utf-8") + 'extern "C" fn nope() -> void\n',
                encoding="utf-8",
            )
            self.assertEqual(ratchet.audit(root, rp, strict=True, emit_json=False), 1)

    def test_unsafe_cell_above_ceiling_is_rejected_and_comments_ignored(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rp = build_minimal_workspace(root)
            p = root / "x/ui/core.kova"
            # Comments & strings mentioning unsafe / UnsafeCell / extern must not trip ratchet.
            base = p.read_text(encoding="utf-8")
            p.write_text(base + '// unsafe UnsafeCell extern "C"\npub const DOC: String = "unsafe UnsafeCell extern"\n', encoding="utf-8")
            self.assertEqual(ratchet.audit(root, rp, strict=True, emit_json=False), 0)
            # Actual code usage exceeding ceiling must fail.
            p.write_text(base + "pub fn bad() -> UnsafeCell[i64] { return UnsafeCell[i64].new(0) }\n", encoding="utf-8")
            self.assertEqual(ratchet.audit(root, rp, strict=True, emit_json=False), 1)

    def test_block_comment_with_quotes_and_template_interpolation_masking(self) -> None:
        # Block comment containing quotes/line-comment must remain masked and preserve exact length.
        src = '/* "note" // still comment\n unsafe { 1 } UnsafeCell extern "C"\n */\npub fn ok() -> i64 { return 1 }\n'
        masked = boundaries.mask_non_code(src)
        self.assertEqual(len(masked), len(src))
        self.assertEqual(masked.count("\n"), src.count("\n"))
        self.assertNotIn("unsafe", masked)
        self.assertNotIn("UnsafeCell", masked)
        self.assertNotIn("extern", masked)

        # Template interpolation `{...}` code must stay unmasked so unsafe/UnsafeCell inside f"{...}" is caught.
        tmpl = 'pub fn msg() -> String { return f"val={unsafe { 1 }} cell={UnsafeCell[i64].new(0)}" }\n'
        masked_tmpl = boundaries.mask_non_code(tmpl)
        self.assertEqual(len(masked_tmpl), len(tmpl))
        self.assertIn("unsafe", masked_tmpl)
        self.assertIn("UnsafeCell", masked_tmpl)
        self.assertNotIn("val=", masked_tmpl)

        # Verify zero length drift across the real x/ui/base.kova file too.
        base_src = (REPO_ROOT / "x/ui/base.kova").read_text(encoding="utf-8")
        self.assertEqual(len(boundaries.mask_non_code(base_src)), len(base_src))

    def test_manifest_parser_rejects_comment_shadowing_trailing_comma_deps_and_missing_caps(self) -> None:
        # 1. Comment before Mod containing `capabilities: []` must NOT shadow real `capabilities: [.ffi]`.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rp = build_minimal_workspace(root)
            p = root / "packages/ui-kit/mod.kova"
            p.write_text(
                "//! capabilities: []\n/* deps: .{} */\n"
                + p.read_text(encoding="utf-8").replace("capabilities: []", "capabilities: [.ffi]"),
                encoding="utf-8",
            )
            self.assertEqual(ratchet.audit(root, rp, strict=True, emit_json=False), 1)

        # 2. Trailing comma / multiline illegal dep must be caught (not silently dropped).
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_minimal_workspace(root)
            p = root / "packages/ui-core/mod.kova"
            p.write_text(
                p.read_text(encoding="utf-8").replace(
                    'app_sdk: .{ path: "../app-sdk" },',
                    'app_sdk: .{ path: "../app-sdk" },\n        ui_kit: .{\n            path: "../ui-kit",\n        },',
                ),
                encoding="utf-8",
            )
            self.assertEqual(boundaries.audit(root), 1)

        # 3. Single-line non-empty illegal dep must be caught cleanly.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_minimal_workspace(root)
            p = root / "packages/ui-pal/mod.kova"
            p.write_text(
                p.read_text(encoding="utf-8").replace("deps: .{},", 'deps: .{ ui_dev: .{ path: "../ui-dev" } },'),
                encoding="utf-8",
            )
            self.assertEqual(boundaries.audit(root), 1)

        # 4. Commented-out path inside `paths: [...]` must NOT be treated as active or dead.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_minimal_workspace(root)
            p = root / "packages/ui-kit/mod.kova"
            p.write_text(
                p.read_text(encoding="utf-8").replace(
                    '"x/ui/kit/btn.kova"]',
                    '"x/ui/kit/btn.kova",\n        // "x/ui/kit/deleted.kova",\n    ]',
                ),
                encoding="utf-8",
            )
            self.assertEqual(boundaries.audit(root), 0)

        # 5. Missing `capabilities:` field must fail closed in both boundaries and ratchet gates.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rp = build_minimal_workspace(root)
            p = root / "packages/ui-kit/mod.kova"
            p.write_text(p.read_text(encoding="utf-8").replace("    capabilities: [],\n", ""), encoding="utf-8")
            self.assertEqual(boundaries.audit(root), 1)
            self.assertEqual(ratchet.audit(root, rp, strict=True, emit_json=False), 1)

        # 6. Non-path external dep in workspace package manifest must fail closed.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            build_minimal_workspace(root)
            p = root / "packages/ui-pal/mod.kova"
            p.write_text(
                p.read_text(encoding="utf-8").replace(
                    "deps: .{},",
                    'deps: .{ ext: .{ url: "https://example.invalid/ext.tar.gz" } },',
                ),
                encoding="utf-8",
            )
            self.assertEqual(boundaries.audit(root), 1)


if __name__ == "__main__":
    unittest.main()

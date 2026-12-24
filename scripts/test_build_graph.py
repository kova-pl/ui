"""Exercise the real mod.kova 5-package workspace and build graph independently of the UI source dialect."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ("kova-ui", "kova_ui_sim", "kova_ui_dev_host", "kova-studio")
EXPORTS = (
    "x/infra/compositor/scene_core.kova",
    "x/ui/paragraph_shaper.kova",
    "x/infra/text/unicode_exports.kova",
)
WORKSPACE_PACKAGES = (
    ("packages/ui-pal", "ui_pal"),
    ("packages/app-sdk", "app_sdk"),
    ("packages/ui-core", "ui_core"),
    ("packages/ui-kit", "ui_kit"),
    ("packages/ui-dev", "ui_dev"),
)


def write(root, name, content):
    dest = root / name
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_text(content, encoding="utf-8")


def copy_workspace_packages(dst_root: Path):
    shutil.copytree(ROOT / "x", dst_root / "x")
    for rel_dir, _pkg_name in WORKSPACE_PACKAGES:
        src_pkg = ROOT / rel_dir
        dst_pkg = dst_root / rel_dir
        shutil.copytree(src_pkg, dst_pkg, ignore=shutil.ignore_patterns("kova-out", ".kova-cache"))


def verify_cycle_rejection(compiler: str):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        shutil.copyfile(ROOT / "mod.kova", root / "mod.kova")
        copy_workspace_packages(root)
        # Inject an illegal backward edge ui_pal -> ui_dev and verify kova rejects the cycle.
        pal_manifest = root / "packages/ui-pal/mod.kova"
        text = pal_manifest.read_text(encoding="utf-8")
        mutated = text.replace("deps: .{},", 'deps: .{ ui_dev: .{ path: "../ui-dev" } },')
        assert mutated != text, "failed to inject cycle into packages/ui-pal/mod.kova"
        pal_manifest.write_text(mutated, encoding="utf-8")
        env = {**os.environ, "KOVA_CACHE_DIR": str(root / ".kova-cache")}
        res = subprocess.run(
            [compiler, "build", "--workspace", "-Dnative=false", "-Dobjects=false"],
            cwd=root,
            env=env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        assert res.returncode != 0, "expected cyclic workspace dependency to fail"
        combined = (res.stdout + "\n" + res.stderr).lower()
        assert "cycl" in combined, f"expected cycle diagnostic, got: {combined}"


def main():
    # Use the consumer's filenames to detect drift between CMake and the producer.
    cmake = "\n".join((ROOT / f).read_text() for f in ("CMakeLists.txt", "tests/CMakeLists.txt"))
    objects = re.findall(r'kova_import_object\(\w+ "([^"]+)"\)', cmake)
    assert len(set(objects)) == len(EXPORTS), (
        f"CMake object count ({len(set(objects))}) != EXPORTS ({len(EXPORTS)}): {objects}"
    )
    compiler = os.environ.get("KOVA_BIN", "kova")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        shutil.copyfile(ROOT / "mod.kova", root / "mod.kova")
        copy_workspace_packages(root)
        for name in TOOLS:
            stem = name.replace("-", "_")
            write(root, f"cmd/{stem}/main.kova", f"package cmd.{stem}\nfn main() -> i64 {{ return 0 }}\n")
        for i, source in enumerate(EXPORTS):
            write(root, source, f"package smoke{i}\n@export\npub fn smoke{i}() -> i64 {{ return {i} }}\n")
        write(root, "include/probe.h", "#define PROBE 1\n")
        write(root, "src/pal/sys_pal.c", '#include "probe.h"\nint probe(void) { return PROBE; }\n')
        write(root, "src/pal/gpu_offscreen.cpp", "// Standalone CLI GPU fallback\n")
        write(root, "CMakeLists.txt", """cmake_minimum_required(VERSION 3.20)
project(probe C)
add_library(probe STATIC src/pal/sys_pal.c
""" + "".join(f"    kova-out/obj/{obj}\n" for obj in objects) + """)
target_include_directories(probe PRIVATE include)
add_custom_command(TARGET probe POST_BUILD COMMAND "${CMAKE_COMMAND}" -E touch native-built)
""")
        env = {**os.environ, "KOVA_CACHE_DIR": str(root / ".kova-cache")}
        # 1. Verify root build graph (tools-only and full native + objects + CMake ordering).
        for native in (False, True):
            args = [] if native else ["-Dnative=false", "-Dobjects=false"]
            subprocess.run([compiler, "build", "--release", *args], cwd=root, env=env, check=True, timeout=180)
            for name in TOOLS:
                exe = name + (".exe" if os.name == "nt" else "")
                subprocess.run([root / "kova-out/bin" / exe], cwd=root, env=env, check=True, timeout=10)
            assert all((root / "kova-out/obj" / obj).is_file() == native for obj in objects)
            assert (root / "build/native-built").is_file() == native
            shutil.rmtree(root / "kova-out")

        # 2. Verify all 5 workspace packages build individually and in topological DAG order.
        for rank, (rel_dir, pkg_name) in enumerate(WORKSPACE_PACKAGES):
            # Check the immediate dependency here, where both packages are visible.
            if rank:
                previous_dir, previous_name = WORKSPACE_PACKAGES[rank - 1]
                manifest = (root / rel_dir / "mod.kova").read_text(encoding="utf-8")
                assert re.search(
                    rf'{previous_name}\s*:\s*\.\{{\s*path:\s*"\.\./{Path(previous_dir).name}"',
                    manifest,
                ), f"missing dependency: {pkg_name} -> {previous_name}"
            subprocess.run([compiler, "test", "src/lib.kova"], cwd=root / rel_dir, env=env, check=True, timeout=120)
            subprocess.run([compiler, "build", "-p", pkg_name], cwd=root, env=env, check=True, timeout=120)
            lib_file = root / rel_dir / "kova-out/lib" / f"lib{pkg_name}.a"
            assert lib_file.is_file(), f"missing library artifact: {lib_file}"
            shutil.rmtree(root / rel_dir / "kova-out")

        subprocess.run(
            [compiler, "build", "--workspace", "-Dnative=false", "-Dobjects=false"],
            cwd=root,
            env=env,
            check=True,
            timeout=180,
        )
        for rel_dir, pkg_name in WORKSPACE_PACKAGES:
            lib_file = root / rel_dir / "kova-out/lib" / f"lib{pkg_name}.a"
            assert lib_file.is_file(), f"missing workspace library artifact: {lib_file}"

    # 3. Verify workspace DAG rejects cyclic dependency edges.
    verify_cycle_rejection(compiler)
    print("Kova 5-package workspace DAG, tools, exported objects and native build ordering passed")


if __name__ == "__main__":
    main()

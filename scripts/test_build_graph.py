"""Exercise the real mod.kova 5-package workspace DAG, compiler checks, capability isolation and build graph."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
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
        env.pop("KOVA_SOURCE_ROOT", None)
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


def verify_real_workspace_package_checks(compiler: str):
    """Run real `kova check` across all 5 packages' full owned x/** module graphs + negative checks."""
    with tempfile.TemporaryDirectory() as tmp:
        cache_dir = Path(tmp) / "cache"
        env = {
            **os.environ,
            "KOVA_SOURCE_ROOT": str(ROOT),
            "KOVA_CACHE_DIR": str(cache_dir),
        }
        # 1. Every workspace package's src/lib.kova must pass real `kova check` over its owned x/** graph.
        for rel_dir, pkg_name in WORKSPACE_PACKAGES:
            lib = ROOT / rel_dir / "src/lib.kova"
            res = subprocess.run(
                [compiler, "check", str(lib)],
                cwd=ROOT,
                env=env,
                capture_output=True,
                text=True,
                timeout=180,
            )
            assert res.returncode == 0, (
                f"kova check failed for {pkg_name} ({lib}):\n{res.stdout}\n{res.stderr}"
            )

        # 2. Pure headless `app-sdk` must pass standalone `kova test` with real x/** resolution.
        res = subprocess.run(
            [compiler, "test", "src/lib.kova"],
            cwd=ROOT / "packages/app-sdk",
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        assert res.returncode == 0, (
            f"kova test failed for app-sdk with KOVA_SOURCE_ROOT:\n{res.stdout}\n{res.stderr}"
        )

    # 3. Negative proof: breaking an owned x/** file must fail `kova check` on its owning package
    #    (proving packages/*/src/lib.kova genuinely compiles its owned module graph, not a stub).
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        shutil.copyfile(ROOT / "mod.kova", root / "mod.kova")
        copy_workspace_packages(root)
        broken = root / "x/app/handoff.kova"
        broken.write_text(
            broken.read_text(encoding="utf-8") + "\nfn __intentional_type_error() -> i64 { return \"bad\" }\n",
            encoding="utf-8",
        )
        env = {
            **os.environ,
            "KOVA_SOURCE_ROOT": str(root),
            "KOVA_CACHE_DIR": str(root / ".kova-cache"),
        }
        res = subprocess.run(
            [compiler, "check", str(root / "packages/app-sdk/src/lib.kova")],
            cwd=root,
            env=env,
            capture_output=True,
            text=True,
            timeout=120,
        )
        assert res.returncode != 0, "expected kova check on app-sdk to fail when owned x/app/handoff.kova breaks"

    # 4. Negative compiler capability isolation proof: `allow_unsafe: []` rejects unsafe with E0980.
    with tempfile.TemporaryDirectory() as tmp:
        probe = Path(tmp) / "cap_probe"
        write(
            probe,
            "mod.kova",
            'Mod {\n    name: "cap_probe",\n    version: "0.5.0",\n    kova: "0.5.0",\n'
            '    deps: .{},\n    paths: ["mod.kova", "src/lib.kova"],\n'
            '    capabilities: [],\n    allow_unsafe: [],\n}\n',
        )
        write(
            probe,
            "src/lib.kova",
            "package cap_probe\npub fn bad(x: i64) -> i64 { return unsafe { x + 1 } }\n",
        )
        env = {**os.environ, "KOVA_CACHE_DIR": str(Path(tmp) / ".kova-cache")}
        res = subprocess.run(
            [compiler, "check", "src/lib.kova"],
            cwd=probe,
            env=env,
            capture_output=True,
            text=True,
            timeout=60,
        )
        combined = res.stdout + "\n" + res.stderr
        assert res.returncode != 0 and "E0980" in combined, (
            f"expected E0980 unsafe policy rejection under allow_unsafe: [], got rc={res.returncode}:\n{combined}"
        )


def main():
    # 0. Verify 100% file-ownership partition, 5-package DAG boundaries, and safety/capability ratchet.
    subprocess.run([sys.executable, str(ROOT / "scripts/check_ui_layer_boundaries.py")], check=True, timeout=60)
    subprocess.run(
        [sys.executable, str(ROOT / "scripts/check_ui_safety_ratchet.py"), "--strict"],
        check=True,
        timeout=60,
    )

    # Use the consumer's filenames to detect drift between CMake and the producer.
    cmake = "\n".join((ROOT / f).read_text() for f in ("CMakeLists.txt", "tests/CMakeLists.txt"))
    objects = re.findall(r'kova_import_object\(\w+ "([^"]+)"\)', cmake)
    assert len(set(objects)) == len(EXPORTS), (
        f"CMake object count ({len(set(objects))}) != EXPORTS ({len(EXPORTS)}): {objects}"
    )
    compiler = os.environ.get("KOVA_BIN", "kova")

    # 1. Verify real compiler `kova check` over all 5 workspace packages' owned x/** graphs + negative tests.
    verify_real_workspace_package_checks(compiler)

    # 2. Verify root build graph (tools-only and full native + objects + CMake ordering) and workspace builds.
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
        env.pop("KOVA_SOURCE_ROOT", None)
        # Root build graph (tools-only and full native + objects + CMake ordering).
        for native in (False, True):
            args = [] if native else ["-Dnative=false", "-Dobjects=false"]
            subprocess.run([compiler, "build", "--release", *args], cwd=root, env=env, check=True, timeout=180)
            for name in TOOLS:
                exe = name + (".exe" if os.name == "nt" else "")
                subprocess.run([root / "kova-out/bin" / exe], cwd=root, env=env, check=True, timeout=10)
            assert all((root / "kova-out/obj" / obj).is_file() == native for obj in objects)
            assert (root / "build/native-built").is_file() == native
            shutil.rmtree(root / "kova-out")

        # Verify all 5 workspace packages build individually and in topological DAG order.
        for rank, (rel_dir, pkg_name) in enumerate(WORKSPACE_PACKAGES):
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
    print("Kova 5-package workspace DAG, compiler checks, capability ratchet, tools, exported objects and native build ordering passed")


if __name__ == "__main__":
    main()

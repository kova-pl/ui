"""Exercise the real mod.kova graph independently of the UI source dialect."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ("kova-ui", "kova_ui_sim", "kova_ui_dev_host")
OPTIONAL_EXPORTS = (
    "x/runtime/kview_rt.kova",
)
EXPORTS = (
    "x/ui/ffi/host_abi_exports.kova",
    "x/infra/compositor/scene_core.kova",
    "x/ui/text_layout.kova",
    "x/infra/text/unicode_exports.kova",
    "tests/pure_kova/state_snap_migration_runner.kova",
    "x/pal/desktop_host_win32.kova",
)


def write(root, name, content):
    dest = root / name
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_text(content, encoding="utf-8")


def main():
    # Use the consumer's filenames to detect drift between CMake and the producer.
    cmake = "\n".join((ROOT / f).read_text() for f in ("CMakeLists.txt", "tests/CMakeLists.txt"))
    objects = re.findall(r'kova_import_object\(\w+ "([^"]+)"\)', cmake)
    assert len(set(objects)) == len(EXPORTS) + len(OPTIONAL_EXPORTS)
    assert "b.option[bool](\"kview\"" in (ROOT / "mod.kova").read_text()
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        shutil.copyfile(ROOT / "mod.kova", root / "mod.kova")
        for name in TOOLS:
            stem = name.replace("-", "_")
            write(root, f"cmd/{stem}/main.kova", f"package cmd.{stem}\nfn main() -> i64 {{ return 0 }}\n")
        for i, source in enumerate(OPTIONAL_EXPORTS + EXPORTS):
            write(root, source, f"package smoke{i}\n@export\npub fn smoke{i}() -> i64 {{ return {i} }}\n")
        write(root, "include/probe.h", "#define PROBE 1\n")
        write(root, "src/pal/sys_pal.c", '#include "probe.h"\nint probe(void) { return PROBE; }\n')
        write(root, "CMakeLists.txt", """cmake_minimum_required(VERSION 3.20)
project(probe C)
add_library(probe STATIC src/pal/sys_pal.c
""" + "".join(f"    kova-out/obj/{obj}\n" for obj in objects) + """)
target_include_directories(probe PRIVATE include)
add_custom_command(TARGET probe POST_BUILD COMMAND "${CMAKE_COMMAND}" -E touch native-built)
""")
        for native in (False, True):
            args = ["-Dnative=false"] if not native else []
            args.append("-Dobjects=false")
            compiler = os.environ.get("KOVA_BIN", "kova")
            subprocess.run([compiler, "build", "--release", *args], cwd=root, check=True, timeout=180)
            for name in TOOLS:
                exe = name + (".exe" if os.name == "nt" else "")
                subprocess.run([root / "kova-out/bin" / exe], cwd=root, check=True, timeout=10)
            assert not any((root / "kova-out/obj" / obj).exists() for obj in objects)
            subprocess.run([compiler, "build", "--release", "-Dkview=true", "-Dnative=false", "-Dobjects=false", "-Dtools=false"], cwd=root, check=True, timeout=180)
            assert (root / "kova-out/obj/kova_kview_rt_pure.o").stat().st_size > 0
            assert (root / "build/native-built").is_file() == native
            shutil.rmtree(root / "kova-out")
    print("Kova tools, exported objects and native build ordering passed")


if __name__ == "__main__":
    main()

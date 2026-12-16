"""The exact trace rejects missing and duplicate cleanup at each handoff."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = "tests/pure_kova/test_owned_jobs.kova"

# Admission failure is synchronous. Cancel before entry never invokes load.
# A suspended load unwinds its own defer before dropping the captured source.
EXPECTED = [
    "drop 2", "refused", "forward", "drop 1", "drop 3", "stale",
    "drop 5", "queued", "drop 4", "drained",
    "suspended", "defer", "drop 6", "settled", "drop 7", "published",
]


def run(*args):
    return subprocess.run(args, cwd=ROOT, check=True, timeout=300, text=True,
                          stdout=subprocess.PIPE).stdout.splitlines()


def check_trace(expected, *args):
    lines = run(*args)
    if lines != expected:
        raise SystemExit(f"expected {expected!r}, got {lines!r}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("compiler")
    args = parser.parse_args()
    compiler = shutil.which(args.compiler)
    if not compiler:
        parser.error("compiler not found")
    kova = str(Path(compiler).resolve())
    for source, expected in (
        (SOURCE, EXPECTED),
        ("tests/pure_kova/test_owned_reply.kova",
         ["drop 2", "drop 1", "drop 3", "unmounted", "drop 4", "settled"]),
    ):
        run(kova, "check", source)
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "jobs"
            for mode in ("--opt=0", "--opt=2"):
                run(kova, "build", source, "--verify-llvm", mode, "-o", exe)
                for _ in range(12):
                    check_trace(expected, exe)
                print(f"PASS {source} {mode} 12 runs, exact cleanup order", flush=True)
        check_trace(expected, kova, "run", source, "--verify-llvm", "--sanitize=mem")
        print(f"PASS {source} with memory checking", flush=True)


if __name__ == "__main__":
    main()

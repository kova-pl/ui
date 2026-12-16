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


def check_trace(*args):
    lines = run(*args)
    if lines != EXPECTED:
        raise SystemExit(f"expected {EXPECTED!r}, got {lines!r}")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("compiler")
    args = parser.parse_args()
    compiler = shutil.which(args.compiler)
    if not compiler:
        parser.error("compiler not found")
    kova = str(Path(compiler).resolve())
    run(kova, "check", SOURCE)
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "jobs"
        for mode in ("--opt=0", "--opt=2"):
            run(kova, "build", SOURCE, "--verify-llvm", mode, "-o", exe)
            for _ in range(12):
                check_trace(exe)
            print(f"PASS {mode} 12 runs, exact cleanup order", flush=True)
    check_trace(kova, "run", SOURCE, "--verify-llvm", "--sanitize=mem")
    print("PASS owned jobs with memory checking", flush=True)


if __name__ == "__main__":
    main()

"""Exercise the public UI APIs and actual terminal frames with one compiler."""
import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MAIN = "cmd/inbox/main.kova"
CASES = (
    ("7x4\n28\n0\nx\nq\n", [0, 0, 4, 8, 0, 0]),
    ("5\n5\nq", [0, 5, 5]),
    ("3x" * 32 + "6\n", [0] * 33 + [6]),
    ("12345678" * 32 + "9\n", [0, 9]),
    ("7", [0]),  # EOF during an outstanding request
)


def run(*args, **kwargs):
    return subprocess.run(args, cwd=ROOT, check=True, timeout=300, text=True, **kwargs)


def frames(command, cases):
    for keys, counts in cases:
        result = run(*command, input=keys, stdout=subprocess.PIPE)
        expected = ["Inbox   [0-9] set unread   [x] reopen   [q] quit"]
        for count in counts:
            expected.extend(["Inbox", f"  Unread  {count}"])
        if result.stdout.splitlines() != expected:
            raise SystemExit(f"{command}: input {keys!r} expected {expected!r}, got {result.stdout!r}")
    print(f"PASS {len(cases)} terminal sequences", flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("compiler")
    parser.add_argument("--app-only", action="store_true")
    args = parser.parse_args()
    compiler = shutil.which(args.compiler)
    if not compiler:
        parser.error("compiler not found")
    kova = str(Path(compiler).resolve())
    print("compiler", kova, hashlib.sha256(Path(kova).read_bytes()).hexdigest(), flush=True)
    run(kova, "check", MAIN)
    run(kova, "lint", MAIN)
    with tempfile.TemporaryDirectory() as directory:
        binary = Path(directory) / "inbox"
        for mode in ("--opt=0", "--opt=2"):
            run(kova, "build", MAIN, mode, "--verify-llvm", "-o", binary)
            print(mode, hashlib.sha256(binary.read_bytes()).hexdigest(), flush=True)
            frames([binary], CASES)
    frames([kova, "run", MAIN, "--verify-llvm", "--sanitize=mem"], CASES[:1])
    if args.app_only:
        return
    run(sys.executable, "scripts/verify_owned_jobs.py", kova)
    for suite in ("notice_tree", "subscription_scope", "task_owner"):
        run(sys.executable, f"tests/negative/check_{suite}.py", kova)
    run(kova, "test", "tests/pure_kova/test_badge_contract.kova")
    for suite in ("task_owner", "latest", "refresh", "async_badge", "controller_entity_store",
                  "subscription_owner_scope", "subscription_owner_rollback",
                  "notice_tree", "drawn_component_lifecycle", "composer_submission",
                  "dock_tab_storage", "markdown_storage", "patch_card_storage",
                  "sum_tree_storage", "table_selection_value", "waveform_storage",
                  "paragraph_shaper_and_rich_doc"):
        run(kova, "run", f"tests/pure_kova/test_{suite}.kova", "--verify-llvm", "--sanitize=mem")
        print(f"PASS {suite}", flush=True)
    for source in ("tests/agent_views/test_agent_interactions.kova",
                   "tests/issues/001_tui/input_test.kova"):
        run(kova, "run", source, "--verify-llvm", "--sanitize=mem")
        print(f"PASS {source}", flush=True)


if __name__ == "__main__":
    main()

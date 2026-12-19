"""Require typed UI contract violations to fail at the offending operation."""
from pathlib import Path
import subprocess
import sys


for case, expected, detail in (
    ("mismatch", "E0202", "expected i64, found String"),
    ("read_only", "E0202", "expected State[i64], found Signal[i64]"),
    ("wait", "E0220", "wait"),
    ("worker", "E0210", "Send"),
    ("owned", "E0881", "NoDrop"),
):
    path = Path(__file__).with_name(f"binding_{case}.kova")
    result = subprocess.run(
        [sys.argv[1], "check", str(path)], text=True, timeout=90,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
    )
    errors = [line for line in result.stdout.splitlines() if "error[" in line]
    if (result.returncode != 1 or len(errors) != 1
            or path.name not in errors[0] or f"error[{expected}]" not in errors[0]
            or detail not in errors[0]):
        raise SystemExit(f"{path.name} expected only {expected} ({detail})\n{result.stdout}")
    print(f"{path.name} rejected with {expected}")

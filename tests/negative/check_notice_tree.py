"""Reject incompatible renderers and reuse of a consumed tree."""
from pathlib import Path
import subprocess
import sys


for name, expected in (
    ("notice_owned_snapshot", "E0881"),
    ("notice_wait", "E0220"),
    ("notice_reuse_tree", "E0208"),
):
    path = Path(__file__).with_name(name + ".kova")
    result = subprocess.run(
        [sys.argv[1], "check", str(path)], text=True, timeout=60,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
    )
    diagnostics = [line for line in result.stdout.splitlines() if "error[" in line]
    if (result.returncode != 1 or len(diagnostics) != 1
            or path.name not in diagnostics[0] or f"error[{expected}]" not in diagnostics[0]):
        raise SystemExit(f"{name} expected only {expected}\n{result.stdout}")
    print(f"{name} rejected with {expected}")

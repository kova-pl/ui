"""Require rejection for the intended reason, including on a fresh checkout."""
from pathlib import Path
import subprocess
import sys

for case, expected in [("borrowed_reply", "E0212"), ("used_reply", "E0208")]:
    path = Path(__file__).with_name(case + ".kova")
    result = subprocess.run([sys.argv[1], "check", str(path)], text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if not result.returncode or not any(path.name in line and f"error[{expected}]" in line
                                        for line in result.stdout.splitlines()):
        raise SystemExit(f"{case} expected {expected}\n{result.stdout}")

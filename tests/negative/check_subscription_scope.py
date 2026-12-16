"""Verify that a scoped host callback cannot block or dispose inline."""
from pathlib import Path
import re
import subprocess
import sys


for name, operation in (("subscription_wait", "wait"), ("subscription_inline_teardown", "close")):
    path = Path(__file__).with_name(name + ".kova")
    result = subprocess.run(
        [sys.argv[1], "check", str(path)], text=True, timeout=60,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
    )
    errors = [line for line in result.stdout.splitlines() if "error[" in line]
    codes = sorted(re.findall(r"error\[(E\d+)\]", result.stdout))
    if (result.returncode != 1 or codes != ["E0220", "E0943"]
            or any(path.name not in line or f"`{operation}`" not in line for line in errors)):
        raise SystemExit(f"{name} did not reject {operation} at the handler\n{result.stdout}")
    print(f"{name} rejected with E0220 and E0943")

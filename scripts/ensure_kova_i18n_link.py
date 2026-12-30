#!/usr/bin/env python3
"""Ensure x/i18n links to the standalone kova-i18n repo's x/i18n package."""

from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    override = os.environ.get("KOVA_I18N_DIR", "").strip()
    i18n_root = Path(override) if override else (repo_root.parent / "kova-i18n")
    target = (i18n_root / "x" / "i18n").resolve()
    link = repo_root / "x" / "i18n"

    if not target.is_dir():
        print(f"error: kova-i18n source directory not found: {target}", file=sys.stderr)
        return 1

    if link.exists() or link.is_symlink():
        try:
            if link.resolve() == target:
                print(f"ok: {link} -> {target}")
                return 0
        except OSError:
            pass
        if os.name == "nt":
            subprocess.run(["cmd", "/c", "rmdir", str(link)], check=True)
        else:
            link.unlink()

    link.parent.mkdir(parents=True, exist_ok=True)
    if os.name == "nt":
        res = subprocess.run(
            ["cmd", "/c", "mklink", "/J", str(link), str(target)],
            capture_output=True,
            text=True,
        )
        if res.returncode != 0:
            print(res.stdout + res.stderr, file=sys.stderr)
            return res.returncode
    else:
        link.symlink_to(target, target_is_directory=True)

    print(f"linked: {link} -> {target}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

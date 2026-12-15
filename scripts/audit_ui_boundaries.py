#!/usr/bin/env python3
"""Check Kova imports against the UI package layer boundaries."""

from __future__ import annotations

import re
import sys
from pathlib import Path

FORBIDDEN_IMPORTS = {
    "pal": {"infra", "ui", "app", "dev", "tooling"},
    "infra": {"ui", "dev", "tooling"},
    "app": {"ui", "dev", "tooling"},
}

COMMENT_OR_LITERAL = re.compile(
    r"""//[^\n]* | /\* | "(?:\\[\s\S]|[^"\\])*" | '(?:\\[\s\S]|[^'\\])*'""",
    re.VERBOSE,
)
BLOCK_DELIMITER = re.compile(r"/\*|\*/")
IMPORT_PATH = re.compile(r"\bimport\s+(x(?:\s*\.\s*[A-Za-z_][A-Za-z_0-9]*)+)")


def mask_comments_and_literals(source: str) -> str:
    """Preserve line numbers and treat comments as whitespace between tokens."""
    parts = []
    start = 0
    while match := COMMENT_OR_LITERAL.search(source, start):
        parts.append(source[start:match.start()])
        end = match.end()
        if match[0] == "/*":
            depth = 1
            for delimiter in BLOCK_DELIMITER.finditer(source, end):
                depth += 1 if delimiter[0] == "/*" else -1
                if depth == 0:
                    end = delimiter.end()
                    break
            else:
                end = len(source)
        masked = re.sub(r"[^\n]", " ", source[match.start():end])
        if match[0].startswith(('"', "'")):
            masked = '"' + masked[1:]
        parts.append(masked)
        start = end
    parts.append(source[start:])
    return "".join(parts)


def main() -> int:
    repo = Path(__file__).resolve().parents[1]
    violations = 0
    for layer, forbidden in FORBIDDEN_IMPORTS.items():
        for path in sorted((repo / "x" / layer).rglob("*.kova")):
            source = path.read_text(encoding="utf-8")
            for match in IMPORT_PATH.finditer(mask_comments_and_literals(source)):
                target = re.sub(r"\s+", "", match[1])
                if target.split(".")[1] in forbidden:
                    line = source.count("\n", 0, match.start()) + 1
                    print(f"{path.relative_to(repo)}:{line}: x/{layer} cannot import {target}", file=sys.stderr)
                    violations += 1
    print(f"UI boundary audit: {violations} violation(s)")
    return 1 if violations else 0


if __name__ == "__main__":
    sys.exit(main())

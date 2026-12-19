#!/usr/bin/env python3
"""Enforce the one-way boundary between the UI and application packages."""

from __future__ import annotations

import re
import sys
from pathlib import Path


COMMENT_OR_LITERAL = re.compile(
    r"""(?P<template>\b(?:f|sql|cmd|log)") | //[^\n]* | /\* |
        "(?:\\[\s\S]|[^"\\])*" | '(?:\\[\s\S]|[^'\\])*'""",
    re.VERBOSE,
)
BLOCK_DELIMITER = re.compile(r"/\*|\*/")
TEMPLATE_TEXT = re.compile(r'\\[^\n]|\{\{|\}\}|["{\n]')
INTERPOLATION_TOKEN = re.compile(
    COMMENT_OR_LITERAL.pattern + r" | [{}\n]",
    re.VERBOSE,
)
IMPORT = re.compile(
    r"(?<![\w.])import\s+x\b(?:\s*\.\s*[A-Za-z_][A-Za-z_0-9]*)*"
)
FORBIDDEN = {
    "ui": ("app",),
    "app": ("ui",),
}


def block_comment_end(source: str, start: int) -> int:
    depth = 1
    for delimiter in BLOCK_DELIMITER.finditer(source, start):
        depth += 1 if delimiter[0] == "/*" else -1
        if depth == 0:
            return delimiter.end()
    return len(source)


def template_end(source: str, start: int) -> int:
    brace_depths = [0]
    while brace_depths:
        interpolation = brace_depths[-1] > 0
        tokens = INTERPOLATION_TOKEN if interpolation else TEMPLATE_TEXT
        match = tokens.search(source, start)
        if match is None:
            return len(source)
        token = match[0]
        start = match.end()
        if token == "\n":
            return match.start()
        if token == "{":
            brace_depths[-1] += 1
        elif interpolation:
            if token == "}":
                brace_depths[-1] -= 1
            elif token == "/*":
                start = block_comment_end(source, start)
            elif match["template"]:
                brace_depths.append(0)
        elif token == '"':
            brace_depths.pop()
    return start


def mask_non_code(source: str) -> str:
    """Mask comments and literals while preserving offsets and line numbers."""
    masked = []
    cursor = 0
    for match in COMMENT_OR_LITERAL.finditer(source):
        end = match.end()
        if match[0] == "/*":
            end = block_comment_end(source, end)
        elif match["template"]:
            end = template_end(source, end)
        masked.append(source[cursor : match.start()])
        masked.append(re.sub(r"[^\n]", " ", source[match.start() : end]))
        cursor = end
    masked.append(source[cursor:])
    return "".join(masked)


def import_line(source: str, offset: int) -> int:
    return source.count("\n", 0, offset) + 1


def check_layer(repo: Path, layer: str, forbidden: tuple[str, ...]) -> int:
    violations = 0
    count = 0
    for path in sorted((repo / "x" / layer).rglob("*.kova")):
        source = path.read_text(encoding="utf-8")
        code = mask_non_code(source)
        for match in IMPORT.finditer(code):
            target = re.sub(r"\s+", "", match[0].split("import", 1)[1])
            components = target.split(".")[1:]
            count += 1
            if components and components[0] in forbidden:
                relative = path.relative_to(repo)
                print(
                    f"{relative}:{import_line(source, match.start())}: "
                    f"x/{layer} cannot import {target}",
                    file=sys.stderr,
                )
                violations += 1
    print(f"x/{layer}: {count} import(s), {violations} forbidden")
    return violations


def audit(repo: Path) -> int:
    violations = sum(
        check_layer(repo, layer, forbidden)
        for layer, forbidden in FORBIDDEN.items()
    )
    print(f"UI layer boundaries: {violations} violation(s)")
    return 1 if violations else 0


def main() -> int:
    return audit(Path(__file__).resolve().parents[1])


if __name__ == "__main__":
    sys.exit(main())

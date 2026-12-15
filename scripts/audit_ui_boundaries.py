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
    r"""(?P<template>\b(?:f|sql|cmd|log)") | //[^\n]* | /\* |
        "(?:\\[\s\S]|[^"\\])*" | '(?:\\[\s\S]|[^'\\])*'""",
    re.VERBOSE,
)
BLOCK_DELIMITER = re.compile(r"/\*|\*/")
TEMPLATE_TEXT = re.compile(r'\\[^\n]|\{\{|\}\}|["{\n]')
INTERPOLATION_TOKEN = re.compile(COMMENT_OR_LITERAL.pattern + r" | [{}\n]", re.VERBOSE)
IMPORT_PATH = re.compile(
    r"(?<![\w.])import\s+(x\b(?:\s*\.\s*[A-Za-z_][A-Za-z_0-9]*)*)"
    r"(?:\s*\.\s*\{([^}]*)\})?"
)
GROUP_MEMBER = re.compile(r"(?:^|,)\s*([A-Za-z_][A-Za-z_0-9]*)")


def block_comment_end(source: str, start: int) -> int:
    depth = 1
    for delimiter in BLOCK_DELIMITER.finditer(source, start):
        depth += 1 if delimiter[0] == "/*" else -1
        if depth == 0:
            return delimiter.end()
    return len(source)


def template_end(source: str, start: int) -> int:
    """Scan text and interpolation tokens until the outer template closes."""
    # Each nested template starts in text mode at brace depth zero.
    brace_depths = [0]
    while brace_depths:
        in_interpolation = brace_depths[-1] > 0
        tokens = INTERPOLATION_TOKEN if in_interpolation else TEMPLATE_TEXT
        match = tokens.search(source, start)
        if match is None:
            return len(source)
        token = match[0]
        start = match.end()
        if token == "\n":
            return match.start()
        if token == "{":
            brace_depths[-1] += 1
        elif in_interpolation:
            if token == "}":
                brace_depths[-1] -= 1
            elif token == "/*":
                start = block_comment_end(source, start)
            elif match["template"]:
                brace_depths.append(0)
        elif token == '"':
            brace_depths.pop()
    return start


def mask_comments_and_literals(source: str) -> str:
    """Preserve line numbers and treat comments as whitespace between tokens."""
    parts = []
    start = 0
    while match := COMMENT_OR_LITERAL.search(source, start):
        parts.append(source[start:match.start()])
        end = match.end()
        if match[0] == "/*":
            end = block_comment_end(source, end)
        elif match["template"]:
            end = template_end(source, end)
        masked = re.sub(r"[^\n]", " ", source[match.start():end])
        if match["template"] or match[0].startswith(('"', "'")):
            masked = '"' + masked[1:]
        parts.append(masked)
        start = end
    parts.append(source[start:])
    return "".join(parts)


def audit(repo: Path) -> int:
    violations = 0
    for layer, forbidden in FORBIDDEN_IMPORTS.items():
        for path in sorted((repo / "x" / layer).rglob("*.kova")):
            source = path.read_text(encoding="utf-8")
            for match in IMPORT_PATH.finditer(mask_comments_and_literals(source)):
                target = re.sub(r"\s+", "", match[1])
                components = target.split(".")
                # `import x.{ui, pal}` names layers in the member list;
                # for deeper imports the first path component determines it.
                targets = ([components[1]] if len(components) > 1 else
                           GROUP_MEMBER.findall(match[2] or ""))
                for layer_name in targets:
                    if layer_name not in forbidden:
                        continue
                    line = source.count("\n", 0, match.start()) + 1
                    dependency = target if len(components) > 1 else f"x.{layer_name}"
                    print(f"{path.relative_to(repo)}:{line}: x/{layer} cannot import {dependency}", file=sys.stderr)
                    violations += 1
    print(f"UI boundary audit: {violations} violation(s)")
    return 1 if violations else 0


def main() -> int:
    return audit(Path(__file__).resolve().parents[1])


if __name__ == "__main__":
    sys.exit(main())

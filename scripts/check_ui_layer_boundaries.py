#!/usr/bin/env python3
"""Check the unidirectional dependency DAG for the Kova UI sources."""

from __future__ import annotations

import re
import sys
from pathlib import Path


COMMENT_OR_LITERAL = re.compile(
    r'''(?P<template>\b(?:f|sql|cmd|log)") | //[^\n]* | /\* |
        "(?:\\[\s\S]|[^"\\])*" | '(?:\\[\s\S]|[^'\\])*' ''',
    re.VERBOSE,
)
BLOCK_DELIMITER = re.compile(r"/\*|\*/")
TEMPLATE_TEXT = re.compile(r'\\[^\n]|\{\{|\}\}|["{\n]')
INTERPOLATION_TOKEN = re.compile(
    COMMENT_OR_LITERAL.pattern + r" | [{}\n]", re.VERBOSE
)
IMPORT = re.compile(r"(?<![\w.])import\s+(x\s*(?:\.\s*[A-Za-z_][A-Za-z_0-9]*)+)")

# The ordering is the allowed dependency direction. A source may import its
# own layer or any layer to its left.
LAYER_ORDER = {
    "pal": 0,
    "infra": 1,
    "app": 2,
    "ui": 3,
    "dev": 4,
    "tooling": 4,
    "view_backend": 4,
}

# `ui-dev` modules are isolated from runtime packages (`ui-pal`, `ui-core`, `ui-kit`).
UI_DEV_PREFIXES = (
    "x.dev",
    "x.tooling",
    "x.view_backend",
    "x.ui.testing",
    "x.infra.headless",
    "x.ui.cdp_",
    "x.ui.dev_isolation",
    "x.ui.incremental_oracle",
    "x.ui.obs_bridge",
    "x.app.mcp",
    "x.app.plugin",
    "x.app.service",
)


def is_ui_dev_source(repo: Path, path: Path) -> bool:
    rel = path.relative_to(repo).as_posix()
    return rel.startswith((
        "x/dev/",
        "x/tooling/",
        "x/view_backend/",
        "x/ui/testing/",
        "x/infra/headless/",
        "x/app/mcp/",
        "x/app/plugin/",
        "x/app/service/",
        "x/ui/cdp_",
        "x/ui/dev_isolation.kova",
        "x/ui/incremental_oracle.kova",
        "x/ui/obs_bridge.kova",
    ))


def is_ui_dev_import(target: str) -> bool:
    for prefix in UI_DEV_PREFIXES:
        if prefix.endswith("_"):
            if target.startswith(prefix):
                return True
        elif target == prefix or target.startswith(prefix + "."):
            return True
    return False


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
    masked: list[str] = []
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


def source_layer(path: Path) -> str:
    return path.parts[path.parts.index("x") + 1]


def check_file(repo: Path, path: Path) -> tuple[int, int]:
    layer = source_layer(path)
    dev_source = is_ui_dev_source(repo, path)
    source = path.read_text(encoding="utf-8")
    code = mask_non_code(source)
    violations = 0
    imports = 0
    for match in IMPORT.finditer(code):
        target = re.sub(r"\s+", "", match.group(1))
        target_layer = target.split(".")[1]
        imports += 1
        invalid = False
        reason = ""
        if layer == "view_backend" and target == "x.pal.sys":
            invalid = True
            reason = "x.view_backend cannot import x.pal.sys"
        elif layer in LAYER_ORDER and target_layer in LAYER_ORDER:
            invalid = LAYER_ORDER[target_layer] > LAYER_ORDER[layer]
            if invalid:
                reason = f"x.{layer} cannot import higher layer {target}"
        if not invalid and not dev_source and is_ui_dev_import(target):
            invalid = True
            reason = f"runtime package cannot import ui-dev module {target}"
        if invalid:
            relative = path.relative_to(repo)
            print(
                f"{relative}:{import_line(source, match.start())}: {reason}",
                file=sys.stderr,
            )
            violations += 1
    return imports, violations


def audit(repo: Path) -> int:
    imports = violations = 0
    for path in sorted((repo / "x").rglob("*.kova")):
        file_imports, file_violations = check_file(repo, path)
        imports += file_imports
        violations += file_violations
    print(f"UI layer boundaries: {imports} import(s), {violations} violation(s)")
    return 1 if violations else 0


def main() -> int:
    return audit(Path(__file__).resolve().parents[1])


if __name__ == "__main__":
    sys.exit(main())

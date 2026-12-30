#!/usr/bin/env python3
"""Check the unidirectional dependency DAG and 6-package workspace partition for Kova UI."""

from __future__ import annotations

from collections import defaultdict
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
PACKAGE_DECL = re.compile(r"^\s*package\s+([A-Za-z_][A-Za-z_0-9.]*)", re.MULTILINE)
IDENT_KEY_RE = re.compile(r"([A-Za-z_][A-Za-z_0-9]*)\s*:")
STRING_LIT_RE = re.compile(r'"((?:\\[\s\S]|[^"\\])*)"')

# Canonical 6-package workspace DAG (app-transport is parallel sibling to ui-core at rank 2).
WORKSPACE_PACKAGES: tuple[tuple[str, str, int], ...] = (
    ("ui-pal", "ui_pal", 0),
    ("app-sdk", "app_sdk", 1),
    ("app-transport", "app_transport", 2),
    ("ui-core", "ui_core", 2),
    ("ui-kit", "ui_kit", 3),
    ("ui-dev", "ui_dev", 4),
)
PACKAGE_RANK: dict[str, int] = {pkg_dir: rank for pkg_dir, _mod, rank in WORKSPACE_PACKAGES}
MOD_NAME_TO_PKG: dict[str, str] = {mod: pkg_dir for pkg_dir, mod, _rank in WORKSPACE_PACKAGES}
EXPECTED_WORKSPACE_VERSION = "0.5.0"
EXPECTED_KOVA_VERSION = "0.5.0"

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

# `ui-dev` modules are isolated from runtime packages (`ui-pal`, `app-sdk`, `ui-core`, `ui-kit`).
UI_DEV_PREFIXES = (
    "x.dev",
    "x.tooling",
    "x.view_backend",
    "x.ui.testing",
    "x.ui.story",
    "x.ui.devtools",
    "x.infra.headless",
    "x.ui.cdp_",
    "x.ui.dev_fast_refresh",
    "x.ui.dev_isolation",
    "x.ui.incremental_oracle",
    "x.ui.obs_bridge",
    "x.app.mcp",
    "x.app.service.ir",
    "x.app.service.compat",
    "x.app.service.codegen",
    "x.app.service.mcp_export",
    "x.app.service",
)


def is_ui_dev_source(repo: Path, path: Path) -> bool:
    rel = path.relative_to(repo).as_posix()
    return rel.startswith((
        "x/dev/",
        "x/tooling/",
        "x/view_backend/",
        "x/ui/testing/",
        "x/ui/story/",
        "x/ui/devtools/",
        "x/infra/headless/",
        "x/app/mcp/",
        "x/app/service/codegen.kova",
        "x/app/service/compat.kova",
        "x/app/service/ir.kova",
        "x/app/service/mcp_export.kova",
        "x/app/service/service.kova",
        "x/ui/cdp_",
        "x/ui/dev_fast_refresh.kova",
        "x/ui/dev_isolation.kova",
        "x/ui/incremental_oracle.kova",
        "x/ui/obs_bridge.kova",
    ))


def is_ui_dev_import(target: str) -> bool:
    for prefix in UI_DEV_PREFIXES:
        if prefix.endswith("_"):
            if target.startswith(prefix):
                return True
        elif prefix == "x.app.service":
            if target == "x.app.service" or target == "x.app.service.service":
                return True
        elif target == prefix or target.startswith(prefix + "."):
            return True
    return False


def _blank_preserving_newlines(chunk: str) -> str:
    return re.sub(r"[^\n]", " ", chunk)


def block_comment_end(source: str, start: int) -> int:
    depth = 1
    for delimiter in BLOCK_DELIMITER.finditer(source, start):
        depth += 1 if delimiter[0] == "/*" else -1
        if depth == 0:
            return delimiter.end()
    return len(source)


def _mask_template(source: str, start: int, out: list[str]) -> int:
    """Mask template literal text while preserving `{...}` interpolation code unmasked."""
    brace_depths = [0]
    pos = start
    while brace_depths:
        interpolation = brace_depths[-1] > 0
        if not interpolation:
            match = TEMPLATE_TEXT.search(source, pos)
            if match is None:
                out.append(_blank_preserving_newlines(source[pos:]))
                return len(source)
            out.append(_blank_preserving_newlines(source[pos : match.start()]))
            token = match[0]
            pos = match.end()
            if token == "\n":
                out.append("\n")
                return pos
            if token == "{":
                out.append("{")
                brace_depths[-1] += 1
            elif token == '"':
                out.append(" ")
                brace_depths.pop()
            else:
                out.append(_blank_preserving_newlines(token))
        else:
            match = INTERPOLATION_TOKEN.search(source, pos)
            if match is None:
                out.append(source[pos:])
                return len(source)
            out.append(source[pos : match.start()])
            token = match[0]
            pos = match.end()
            if token == "\n":
                out.append("\n")
                return pos
            if token == "{":
                out.append("{")
                brace_depths[-1] += 1
            elif token == "}":
                out.append("}")
                brace_depths[-1] -= 1
            elif token == "/*":
                end = block_comment_end(source, pos)
                out.append(_blank_preserving_newlines(source[match.start() : end]))
                pos = end
            elif match["template"]:
                out.append(_blank_preserving_newlines(token))
                brace_depths.append(0)
            else:
                out.append(_blank_preserving_newlines(token))
    return pos


def mask_non_code(source: str) -> str:
    """Mask comments and string/char literals while preserving exact offsets, newlines, and template `{...}` code."""
    masked: list[str] = []
    cursor = 0
    while cursor < len(source):
        match = COMMENT_OR_LITERAL.search(source, cursor)
        if match is None:
            masked.append(source[cursor:])
            break
        masked.append(source[cursor : match.start()])
        token = match[0]
        if token == "/*":
            end = block_comment_end(source, match.end())
            masked.append(_blank_preserving_newlines(source[match.start() : end]))
            cursor = end
        elif match["template"]:
            masked.append(_blank_preserving_newlines(token))
            cursor = _mask_template(source, match.end(), masked)
        else:
            masked.append(_blank_preserving_newlines(token))
            cursor = match.end()
    return "".join(masked)


def strip_comments_preserve_strings(source: str) -> str:
    """Strip `//` and nested `/* ... */` comments while preserving string/char literals intact."""
    out: list[str] = []
    cursor = 0
    while cursor < len(source):
        match = COMMENT_OR_LITERAL.search(source, cursor)
        if match is None:
            out.append(source[cursor:])
            break
        out.append(source[cursor : match.start()])
        token = match[0]
        if token == "/*":
            end = block_comment_end(source, match.end())
            out.append(_blank_preserving_newlines(source[match.start() : end]))
            cursor = end
        elif token.startswith("//"):
            out.append(_blank_preserving_newlines(token))
            cursor = match.end()
        else:
            out.append(token)
            cursor = match.end()
    return "".join(out)


def _skip_ws(text: str, pos: int) -> int:
    n = len(text)
    while pos < n and text[pos].isspace():
        pos += 1
    return pos


def _scan_balanced(text: str, start: int, open_ch: str, close_ch: str) -> tuple[str, int] | None:
    """Given `text[start] == open_ch`, return `(inner_text, end_pos)` respecting quoted strings."""
    if start >= len(text) or text[start] != open_ch:
        return None
    depth = 0
    pos = start
    n = len(text)
    while pos < n:
        ch = text[pos]
        if ch in ('"', "'"):
            m = COMMENT_OR_LITERAL.match(text, pos)
            pos = m.end() if m else pos + 1
            continue
        if ch == open_ch:
            depth += 1
        elif ch == close_ch:
            depth -= 1
            if depth == 0:
                return text[start + 1 : pos], pos + 1
        pos += 1
    return None


def _parse_top_level_fields(body: str) -> dict[str, str]:
    """Parse `key: value` fields at depth 0 inside a `{ ... }` record body."""
    fields: dict[str, str] = {}
    pos = 0
    n = len(body)
    while pos < n:
        pos = _skip_ws(body, pos)
        if pos >= n:
            break
        if body[pos] == ",":
            pos += 1
            continue
        km = IDENT_KEY_RE.match(body, pos)
        if not km:
            pos += 1
            continue
        key = km.group(1)
        val_start = _skip_ws(body, km.end())
        val_pos = val_start
        depth_brace = 0
        depth_bracket = 0
        depth_paren = 0
        while val_pos < n:
            ch = body[val_pos]
            if ch in ('"', "'"):
                sm = COMMENT_OR_LITERAL.match(body, val_pos)
                val_pos = sm.end() if sm else val_pos + 1
                continue
            if ch == "{":
                depth_brace += 1
            elif ch == "}":
                depth_brace -= 1
            elif ch == "[":
                depth_bracket += 1
            elif ch == "]":
                depth_bracket -= 1
            elif ch == "(":
                depth_paren += 1
            elif ch == ")":
                depth_paren -= 1
            elif ch == "," and depth_brace == 0 and depth_bracket == 0 and depth_paren == 0:
                break
            val_pos += 1
        fields[key] = body[val_start:val_pos].strip()
        pos = val_pos + 1
    return fields


def _parse_string_list(raw: str) -> tuple[list[str], list[str]]:
    """Parse a `[ ... ]` list of string literals, returning `(items, invalid_tokens)`."""
    bal = _scan_balanced(raw.strip(), 0, "[", "]")
    if bal is None:
        return [], [raw.strip()]
    inner, _end = bal
    items: list[str] = []
    invalid: list[str] = []
    pos = 0
    n = len(inner)
    while pos < n:
        pos = _skip_ws(inner, pos)
        if pos >= n:
            break
        if inner[pos] == ",":
            pos += 1
            continue
        sm = STRING_LIT_RE.match(inner, pos)
        if sm:
            items.append(sm.group(1))
            pos = sm.end()
        else:
            tok_end = pos
            while tok_end < n and inner[tok_end] not in ",\n":
                tok_end += 1
            invalid.append(inner[pos:tok_end].strip())
            pos = tok_end
    return items, invalid


def _parse_tag_list(raw: str) -> tuple[list[str], list[str]]:
    """Parse a `[ ... ]` list of `.tag` or `\"tag\"` capability/unsafe items."""
    bal = _scan_balanced(raw.strip(), 0, "[", "]")
    if bal is None:
        return [], [raw.strip()]
    inner, _end = bal
    items: list[str] = []
    invalid: list[str] = []
    pos = 0
    n = len(inner)
    while pos < n:
        pos = _skip_ws(inner, pos)
        if pos >= n:
            break
        if inner[pos] == ",":
            pos += 1
            continue
        if inner[pos] == ".":
            im = re.match(r"\.([A-Za-z_][A-Za-z_0-9]*)", inner[pos:])
            if im:
                items.append(im.group(1))
                pos += im.end()
                continue
        sm = STRING_LIT_RE.match(inner, pos)
        if sm:
            items.append(sm.group(1))
            pos = sm.end()
            continue
        tok_end = pos
        while tok_end < n and inner[tok_end] not in ",\n":
            tok_end += 1
        invalid.append(inner[pos:tok_end].strip())
        pos = tok_end
    return items, invalid


def import_line(source: str, offset: int) -> int:
    return source.count("\n", 0, offset) + 1


def source_layer(path: Path) -> str:
    return path.parts[path.parts.index("x") + 1]


def parse_package_manifest(manifest_path: Path) -> dict[str, object]:
    """Parse `Mod { ... }` fields cleanly after stripping comments while preserving string literals."""
    raw = manifest_path.read_text(encoding="utf-8")
    clean = strip_comments_preserve_strings(raw)
    parse_errors: list[str] = []

    mod_m = re.search(r"\bMod\s*\{", clean)
    if not mod_m:
        return {
            "name": "",
            "version": "",
            "kova": "",
            "deps": [],
            "invalid_deps": [],
            "paths": [],
            "has_capabilities": False,
            "capabilities": [],
            "has_allow_unsafe": False,
            "allow_unsafe": [],
            "parse_errors": ["missing `Mod { ... }` block"],
        }

    bal = _scan_balanced(clean, mod_m.end() - 1, "{", "}")
    if bal is None:
        return {
            "name": "",
            "version": "",
            "kova": "",
            "deps": [],
            "invalid_deps": [],
            "paths": [],
            "has_capabilities": False,
            "capabilities": [],
            "has_allow_unsafe": False,
            "allow_unsafe": [],
            "parse_errors": ["unterminated `Mod { ... }` block"],
        }

    fields = _parse_top_level_fields(bal[0])

    def _str_field(key: str) -> str:
        val = fields.get(key, "")
        sm = STRING_LIT_RE.fullmatch(val)
        return sm.group(1) if sm else ""

    deps: list[tuple[str, str]] = []
    invalid_deps: list[str] = []
    if "deps" in fields:
        deps_val = fields["deps"].strip()
        brace_idx = 1 if deps_val.startswith(".{") else (0 if deps_val.startswith("{") else -1)
        deps_bal = _scan_balanced(deps_val, brace_idx, "{", "}") if brace_idx >= 0 else None
        if deps_bal is None:
            invalid_deps.append(f"malformed deps block: {deps_val}")
        else:
            dep_entries = _parse_top_level_fields(deps_bal[0])
            for dep_mod, dep_spec in dep_entries.items():
                ds = dep_spec.strip()
                db_idx = 1 if ds.startswith(".{") else (0 if ds.startswith("{") else -1)
                ds_bal = _scan_balanced(ds, db_idx, "{", "}") if db_idx >= 0 else None
                if ds_bal is None:
                    invalid_deps.append(f"{dep_mod}: unsupported non-path dep `{ds}`")
                    continue
                sub = _parse_top_level_fields(ds_bal[0])
                extra_keys = sorted(k for k in sub if k != "path")
                path_val = sub.get("path", "")
                pm = STRING_LIT_RE.fullmatch(path_val)
                if not pm or extra_keys:
                    invalid_deps.append(f"{dep_mod}: unsupported dep spec `{ds}`")
                    continue
                deps.append((dep_mod, pm.group(1)))

    paths: list[str] = []
    if "paths" in fields:
        paths, bad_paths = _parse_string_list(fields["paths"])
        for bp in bad_paths:
            parse_errors.append(f"invalid entry in `paths`: `{bp}`")

    has_capabilities = "capabilities" in fields
    capabilities: list[str] = []
    if has_capabilities:
        capabilities, bad_caps = _parse_tag_list(fields["capabilities"])
        for bc in bad_caps:
            parse_errors.append(f"invalid entry in `capabilities`: `{bc}`")

    has_allow_unsafe = "allow_unsafe" in fields
    allow_unsafe: list[str] = []
    if has_allow_unsafe:
        allow_unsafe, bad_au = _parse_tag_list(fields["allow_unsafe"])
        for ba in bad_au:
            parse_errors.append(f"invalid entry in `allow_unsafe`: `{ba}`")

    return {
        "name": _str_field("name"),
        "version": _str_field("version"),
        "kova": _str_field("kova"),
        "deps": deps,
        "invalid_deps": invalid_deps,
        "paths": paths,
        "has_capabilities": has_capabilities,
        "capabilities": capabilities,
        "has_allow_unsafe": has_allow_unsafe,
        "allow_unsafe": allow_unsafe,
        "parse_errors": parse_errors,
    }


def load_workspace_partition(repo: Path) -> tuple[dict[str, str], dict[str, list[str]], list[str]]:
    """Validate 100% file-ownership partition & manifest invariants across the 5 workspace packages."""
    owners: dict[str, str] = {}
    pkg_x_files: dict[str, list[str]] = {}
    errors: list[str] = []

    for pkg_dir, expected_mod, rank in WORKSPACE_PACKAGES:
        pkg_root = repo / "packages" / pkg_dir
        manifest_path = pkg_root / "mod.kova"
        if not manifest_path.is_file():
            errors.append(f"packages/{pkg_dir}/mod.kova: missing workspace package manifest")
            pkg_x_files[pkg_dir] = []
            continue

        manifest = parse_package_manifest(manifest_path)
        for pe in manifest["parse_errors"]:
            errors.append(f"packages/{pkg_dir}/mod.kova: {pe}")
        if not manifest["has_capabilities"]:
            errors.append(f"packages/{pkg_dir}/mod.kova: missing required `capabilities: [...]` declaration")
        if manifest["name"] != expected_mod:
            errors.append(
                f"packages/{pkg_dir}/mod.kova: expected name `{expected_mod}`, got `{manifest['name']}`"
            )
        if manifest["version"] != EXPECTED_WORKSPACE_VERSION:
            errors.append(
                f"packages/{pkg_dir}/mod.kova: expected version `{EXPECTED_WORKSPACE_VERSION}`, got `{manifest['version']}`"
            )
        if manifest["kova"] != EXPECTED_KOVA_VERSION:
            errors.append(
                f"packages/{pkg_dir}/mod.kova: expected kova `{EXPECTED_KOVA_VERSION}`, got `{manifest['kova']}`"
            )

        # Verify strict acyclic DAG on manifest deps (reject malformed/non-path deps too).
        for bad_dep in manifest["invalid_deps"]:
            errors.append(f"packages/{pkg_dir}/mod.kova: {bad_dep}")
        for dep_mod, dep_path in manifest["deps"]:
            dep_pkg = MOD_NAME_TO_PKG.get(dep_mod)
            if dep_pkg is None:
                errors.append(f"packages/{pkg_dir}/mod.kova: unknown workspace dep `{dep_mod}`")
                continue
            if PACKAGE_RANK[dep_pkg] >= rank:
                errors.append(
                    f"packages/{pkg_dir}/mod.kova: illegal DAG edge `{pkg_dir}` (rank {rank}) -> `{dep_pkg}` (rank {PACKAGE_RANK[dep_pkg]})"
                )
            expected_rel = f"../{dep_pkg}"
            if dep_path != expected_rel:
                errors.append(
                    f"packages/{pkg_dir}/mod.kova: dep `{dep_mod}` path `{dep_path}` != `{expected_rel}`"
                )

        seen_in_pkg: set[str] = set()
        owned: list[str] = []
        for entry in manifest["paths"]:
            if entry in seen_in_pkg:
                errors.append(f"packages/{pkg_dir}/mod.kova: duplicate path entry `{entry}`")
                continue
            seen_in_pkg.add(entry)
            if entry.startswith("x/"):
                disk_path = repo / entry
                if not disk_path.is_file():
                    errors.append(f"packages/{pkg_dir}/mod.kova: dead path `{entry}` does not exist")
                    continue
                if entry in owners:
                    errors.append(
                        f"packages/{pkg_dir}/mod.kova: duplicate ownership of `{entry}` (already owned by `{owners[entry]}`)"
                    )
                    continue
                owners[entry] = pkg_dir
                owned.append(entry)
            else:
                local_path = pkg_root / entry
                if not local_path.is_file():
                    errors.append(
                        f"packages/{pkg_dir}/mod.kova: dead local path `packages/{pkg_dir}/{entry}` does not exist"
                    )
        pkg_x_files[pkg_dir] = sorted(owned)

    # Check 0 orphans across x/**.
    all_x = sorted(p.relative_to(repo).as_posix() for p in (repo / "x").rglob("*.kova"))
    for rel in all_x:
        if rel not in owners:
            errors.append(f"{rel}: orphan file in x/ not owned by any workspace package in packages/*/mod.kova")

    return owners, pkg_x_files, errors


def check_workspace_lib_entries(
    repo: Path,
    pkg_x_files: dict[str, list[str]],
    file_decls: dict[str, str],
    mod_to_ws: dict[str, str],
) -> list[str]:
    """Verify every packages/<pkg>/src/lib.kova compiles all owned modules and stays inside its DAG cone."""
    errors: list[str] = []
    for pkg_dir, _mod, rank in WORKSPACE_PACKAGES:
        lib_path = repo / "packages" / pkg_dir / "src" / "lib.kova"
        if not lib_path.is_file():
            errors.append(f"packages/{pkg_dir}/src/lib.kova: missing package entry file")
            continue
        source = lib_path.read_text(encoding="utf-8")
        code = mask_non_code(source)
        imported = {re.sub(r"\s+", "", m.group(1)) for m in IMPORT.finditer(code)}
        owned_files = pkg_x_files.get(pkg_dir, [])
        expected_modules = sorted({file_decls[f] for f in owned_files if f in file_decls})

        for mod in expected_modules:
            if mod not in imported:
                errors.append(
                    f"packages/{pkg_dir}/src/lib.kova: missing import `{mod}` for owned module"
                )

        for imp in sorted(imported):
            tws = resolve_target_package(imp, mod_to_ws)
            if tws is None:
                errors.append(f"packages/{pkg_dir}/src/lib.kova: unresolved x.* import `{imp}`")
            elif PACKAGE_RANK[tws] > rank:
                errors.append(
                    f"packages/{pkg_dir}/src/lib.kova: illegal higher-layer import `{imp}` owned by `{tws}`"
                )

        file_cnt_m = re.search(r"\bOWNED_FILE_COUNT\s*:\s*i64\s*=\s*(\d+)", code)
        mod_cnt_m = re.search(r"\bOWNED_MODULE_COUNT\s*:\s*i64\s*=\s*(\d+)", code)
        if not file_cnt_m or int(file_cnt_m.group(1)) != len(owned_files):
            errors.append(
                f"packages/{pkg_dir}/src/lib.kova: OWNED_FILE_COUNT does not match manifest ({len(owned_files)})"
            )
        if not mod_cnt_m or int(mod_cnt_m.group(1)) != len(expected_modules):
            errors.append(
                f"packages/{pkg_dir}/src/lib.kova: OWNED_MODULE_COUNT does not match owned modules ({len(expected_modules)})"
            )
    return errors


def resolve_target_package(target: str, mod_to_ws: dict[str, str]) -> str | None:
    cur = target
    while cur and cur != "x":
        if cur in mod_to_ws:
            return mod_to_ws[cur]
        cur = cur.rsplit(".", 1)[0] if "." in cur else ""
    return None


def check_file(
    repo: Path,
    path: Path,
    owners: dict[str, str],
    mod_to_ws: dict[str, str],
) -> tuple[int, int]:
    layer = source_layer(path)
    dev_source = is_ui_dev_source(repo, path)
    rel = path.relative_to(repo).as_posix()
    src_ws = owners.get(rel)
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
        if not invalid and src_ws is not None:
            tws = resolve_target_package(target, mod_to_ws)
            if tws is not None and PACKAGE_RANK[tws] > PACKAGE_RANK[src_ws]:
                invalid = True
                reason = (
                    f"workspace package `{src_ws}` (rank {PACKAGE_RANK[src_ws]}) "
                    f"cannot import `{target}` owned by higher-ranked package `{tws}` (rank {PACKAGE_RANK[tws]})"
                )
        if invalid:
            print(
                f"{rel}:{import_line(source, match.start())}: {reason}",
                file=sys.stderr,
            )
            violations += 1
    return imports, violations


def audit(repo: Path) -> int:
    owners, pkg_x_files, manifest_errors = load_workspace_partition(repo)

    # Map every x/** file to its declared package name and verify no multi-file package is split.
    file_decls: dict[str, str] = {}
    decl_owners: dict[str, set[str]] = defaultdict(set)
    mod_to_ws: dict[str, str] = {}
    all_x_paths = sorted((repo / "x").rglob("*.kova"))

    for path in all_x_paths:
        rel = path.relative_to(repo).as_posix()
        ws = owners.get(rel)
        source = path.read_text(encoding="utf-8")
        m = PACKAGE_DECL.search(mask_non_code(source))
        if m:
            decl = m.group(1)
            file_decls[rel] = decl
            if ws is not None:
                decl_owners[decl].add(ws)
        else:
            manifest_errors.append(f"{rel}: missing `package ...` declaration")
        if ws is not None:
            stem_mod = rel[:-5].replace("/", ".")
            mod_to_ws[stem_mod] = ws
            parts = rel[:-5].split("/")
            if len(parts) >= 2 and parts[-1] == parts[-2]:
                mod_to_ws[".".join(parts[:-1])] = ws

    for decl, ws_set in sorted(decl_owners.items()):
        if len(ws_set) > 1:
            manifest_errors.append(
                f"package `{decl}` is split across multiple workspace packages: {sorted(ws_set)}"
            )
        elif len(ws_set) == 1:
            mod_to_ws[decl] = next(iter(ws_set))

    manifest_errors.extend(check_workspace_lib_entries(repo, pkg_x_files, file_decls, mod_to_ws))

    violations = 0
    for err in manifest_errors:
        print(err, file=sys.stderr)
        violations += 1

    imports = 0
    for path in all_x_paths:
        file_imports, file_violations = check_file(repo, path, owners, mod_to_ws)
        imports += file_imports
        violations += file_violations

    print(
        f"UI layer boundaries & 6-package DAG: {len(all_x_paths)} file(s), "
        f"{imports} import(s), {violations} violation(s)"
    )
    return 1 if violations else 0


def main() -> int:
    return audit(Path(__file__).resolve().parents[1])


if __name__ == "__main__":
    sys.exit(main())

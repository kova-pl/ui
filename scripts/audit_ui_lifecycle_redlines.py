#!/usr/bin/env python3
"""Static UI Lifecycle Redline Audit Gate (`KOV-1759` / `KOV-1761` M4).

Enforces the Kova v0.5.0 UI Manager ownership redlines across `x/ui/` (and any
explicitly passed `.kova` files or git diff ranges):

  1. `raw_pointer`          : `*mut`, `*const`, `ptr.from_addr`, `ptr_load`, `ptr_store`
  2. `unsafe_block`         : `unsafe` keyword in code
  3. `single_elem_container`: `BoundedVec[...].new(1)`, `BoundedVec[...].with_capacity(1)`,
                              `Vec[...].with_capacity(1)` (single-element shared-state cells)
  4. `diag_suppression`     : `@allow(...)`, `#[allow(...)]`, `nolint`, `suppress_diag`,
                              `kova:ignore`, `kova:allow`, `disable-diag`

Comments (`// ...`) and string literals are stripped before rule matching (except
diagnostic-suppression pragmas in comments, which ARE intentionally checked).

Modes:
  - Default / `--baseline <path>`: compares per-file violation counts against a
    checked-in baseline JSON (`scripts/ui_lifecycle_redline_baseline.json`) and
    fails if ANY file exceeds its baseline budget or any newly added file has > 0
    violations (ratchet-only: violations may only stay flat or decrease).
  - `--strict`: fails if ANY violation exists in the scanned targets (0 tolerance).
  - `--diff-base <rev>`: inspects `git diff -U0 <rev>` added lines (`+`) and fails
    if ANY added line in `x/ui/**/*.kova` introduces a redline violation.
  - `--write-baseline <path>`: regenerates the baseline JSON from current `x/ui/`.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Tuple


RULE_RAW_POINTER = "raw_pointer"
RULE_UNSAFE = "unsafe_block"
RULE_SINGLE_ELEM_CONTAINER = "single_elem_container"
RULE_DIAG_SUPPRESSION = "diag_suppression"

ALL_RULES = (
    RULE_RAW_POINTER,
    RULE_UNSAFE,
    RULE_SINGLE_ELEM_CONTAINER,
    RULE_DIAG_SUPPRESSION,
)

RE_RAW_POINTER = re.compile(
    r"(?:\*mut\b|\*const\b|\bptr\.from_addr\b|\bptr_load\b|\bptr_store\b)"
)
RE_UNSAFE = re.compile(r"\bunsafe\b")
RE_SINGLE_ELEM_CONTAINER = re.compile(
    r"\b(?:BoundedVec|Vec)\s*\[[^\]]+\]\s*\.\s*(?:new|with_capacity)\s*\(\s*1\s*\)"
)
RE_DIAG_SUPPRESSION = re.compile(
    r"(?:@allow\s*\(|#\[\s*allow\s*\(|\bnolint\b|\bsuppress_diag\b|\bkova\s*:\s*(?:ignore|allow|nolint)\b|\bdisable[-_]diag\b)",
    re.IGNORECASE,
)


@dataclass
class Violation:
    file: str
    line: int
    rule: str
    snippet: str


def strip_comments_and_strings(line: str) -> str:
    """Removes `//` line comments and double-quoted string literals for code-only rules."""
    out: List[str] = []
    in_str = False
    escaped = False
    i = 0
    n = len(line)
    while i < n:
        ch = line[i]
        if in_str:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            out.append('""')
            i += 1
            continue
        if ch == "/" and i + 1 < n and line[i + 1] == "/":
            break
        out.append(ch)
        i += 1
    return "".join(out)


def scan_line(rel_path: str, line_no: int, raw_line: str) -> List[Violation]:
    """Scans a single source line and returns any redline violations."""
    violations: List[Violation] = []
    code = strip_comments_and_strings(raw_line)
    snippet = raw_line.strip()

    if RE_RAW_POINTER.search(code):
        violations.append(Violation(rel_path, line_no, RULE_RAW_POINTER, snippet))
    if RE_UNSAFE.search(code):
        violations.append(Violation(rel_path, line_no, RULE_UNSAFE, snippet))
    if RE_SINGLE_ELEM_CONTAINER.search(code):
        violations.append(Violation(rel_path, line_no, RULE_SINGLE_ELEM_CONTAINER, snippet))
    # Diagnostic suppression pragmas may appear in attributes OR comments.
    if RE_DIAG_SUPPRESSION.search(raw_line):
        violations.append(Violation(rel_path, line_no, RULE_DIAG_SUPPRESSION, snippet))
    return violations


def scan_file(path: Path, repo_root: Path) -> List[Violation]:
    try:
        rel = path.resolve().relative_to(repo_root.resolve()).as_posix()
    except ValueError:
        rel = path.as_posix()
    violations: List[Violation] = []
    text = path.read_text(encoding="utf-8", errors="replace")
    for idx, line in enumerate(text.splitlines(), start=1):
        violations.extend(scan_line(rel, idx, line))
    return violations


def collect_kova_files(repo_root: Path, targets: List[str]) -> List[Path]:
    paths: List[Path] = []
    for t in targets:
        p = (repo_root / t) if not Path(t).is_absolute() else Path(t)
        if p.is_file() and p.suffix == ".kova":
            paths.append(p)
        elif p.is_dir():
            paths.extend(sorted(p.rglob("*.kova")))
    return sorted(set(paths))


def summarize_by_file(violations: Iterable[Violation]) -> Dict[str, Dict[str, int]]:
    summary: Dict[str, Dict[str, int]] = {}
    for v in violations:
        per_file = summary.setdefault(v.file, {r: 0 for r in ALL_RULES})
        per_file[v.rule] += 1
    return dict(sorted(summary.items()))


def scan_git_diff(repo_root: Path, diff_base: str, pathspecs: List[str]) -> List[Violation]:
    cmd = ["git", "diff", "-U0", diff_base, "--"] + pathspecs
    proc = subprocess.run(cmd, cwd=repo_root, capture_output=True, text=True, check=True)
    violations: List[Violation] = []
    current_file: Optional[str] = None
    current_line = 0
    for line in proc.stdout.splitlines():
        if line.startswith("+++ b/"):
            current_file = line[6:].strip()
            continue
        if line.startswith("@@ "):
            m = re.search(r"\+(\d+)(?:,\d+)?", line)
            if m:
                current_line = int(m.group(1))
            continue
        if line.startswith("+") and not line.startswith("+++"):
            if current_file and current_file.endswith(".kova"):
                violations.extend(scan_line(current_file, current_line, line[1:]))
            current_line += 1
    return violations


def check_against_baseline(
    current: Dict[str, Dict[str, int]],
    baseline: Dict[str, Dict[str, int]],
    scanned_rel_files: Iterable[str],
) -> Tuple[List[str], List[str]]:
    """Returns (regressions, improvements) comparing `current` against `baseline`."""
    regressions: List[str] = []
    improvements: List[str] = []
    all_files = sorted(set(current.keys()) | set(scanned_rel_files))
    for rel in all_files:
        cur_counts = current.get(rel, {r: 0 for r in ALL_RULES})
        base_counts = baseline.get(rel, {r: 0 for r in ALL_RULES})
        for rule in ALL_RULES:
            cur_n = cur_counts.get(rule, 0)
            base_n = base_counts.get(rule, 0)
            if cur_n > base_n:
                regressions.append(
                    f"{rel}: rule={rule} increased from baseline {base_n} -> {cur_n}"
                )
            elif cur_n < base_n:
                improvements.append(
                    f"{rel}: rule={rule} reduced {base_n} -> {cur_n}"
                )
    return regressions, improvements


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Static UI lifecycle redline audit gate.")
    parser.add_argument(
        "--repo-root",
        default=str(Path(__file__).resolve().parent.parent),
        help="Repository root directory.",
    )
    parser.add_argument(
        "--targets",
        nargs="+",
        default=["x/ui"],
        help="Relative paths (files or directories) to audit.",
    )
    parser.add_argument(
        "--strict",
        action="store_true",
        help="Fail on ANY violation (zero tolerance).",
    )
    parser.add_argument(
        "--baseline",
        default=None,
        help="Baseline JSON file for ratchet checking (defaults to scripts/ui_lifecycle_redline_baseline.json when present and not --strict/--diff-base).",
    )
    parser.add_argument(
        "--write-baseline",
        default=None,
        help="Write current per-file violation counts to the given baseline JSON path and exit 0.",
    )
    parser.add_argument(
        "--diff-base",
        default=None,
        help="Audit only added lines in `git diff <diff-base> -- <targets>` (zero tolerance for new violations).",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON output.",
    )
    args = parser.parse_args(argv)
    repo_root = Path(args.repo_root).resolve()

    if args.diff_base:
        violations = scan_git_diff(repo_root, args.diff_base, args.targets)
        totals = {r: 0 for r in ALL_RULES}
        for v in violations:
            totals[v.rule] += 1
        if args.json:
            print(json.dumps({
                "mode": "diff",
                "diff_base": args.diff_base,
                "totals": totals,
                "violations": [asdict(v) for v in violations],
                "pass": len(violations) == 0,
            }, indent=2))
        else:
            print(f"[ui-redline-gate] mode=diff base={args.diff_base} violations={len(violations)}")
            for v in violations[:50]:
                print(f"  {v.file}:{v.line} [{v.rule}] {v.snippet}")
            print("[ui-redline-gate] " + ("PASS" if not violations else "FAIL"))
        return 0 if not violations else 1

    files = collect_kova_files(repo_root, args.targets)
    violations: List[Violation] = []
    scanned_rels: List[str] = []
    for f in files:
        try:
            scanned_rels.append(f.resolve().relative_to(repo_root).as_posix())
        except ValueError:
            scanned_rels.append(f.as_posix())
        violations.extend(scan_file(f, repo_root))

    summary = summarize_by_file(violations)
    totals = {r: 0 for r in ALL_RULES}
    for v in violations:
        totals[v.rule] += 1

    if args.write_baseline:
        out_path = Path(args.write_baseline)
        if not out_path.is_absolute():
            out_path = repo_root / out_path
        payload = {
            "schema_version": 1,
            "rules": list(ALL_RULES),
            "targets": args.targets,
            "totals": totals,
            "files": summary,
        }
        out_path.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        print(f"[ui-redline-gate] wrote baseline to {out_path} ({len(summary)} files with legacy violations, totals={totals})")
        return 0

    if args.strict:
        passed = len(violations) == 0
        if args.json:
            print(json.dumps({
                "mode": "strict",
                "files_scanned": len(files),
                "totals": totals,
                "violations": [asdict(v) for v in violations],
                "pass": passed,
            }, indent=2))
        else:
            print(f"[ui-redline-gate] mode=strict files={len(files)} totals={totals}")
            for v in violations[:50]:
                print(f"  {v.file}:{v.line} [{v.rule}] {v.snippet}")
            print("[ui-redline-gate] " + ("PASS" if passed else "FAIL"))
        return 0 if passed else 1

    baseline_path = Path(args.baseline) if args.baseline else (repo_root / "scripts" / "ui_lifecycle_redline_baseline.json")
    if not baseline_path.is_absolute():
        baseline_path = repo_root / baseline_path
    if not baseline_path.exists():
        print(f"[ui-redline-gate] ERROR: baseline file not found: {baseline_path}", file=sys.stderr)
        return 2

    baseline_doc = json.loads(baseline_path.read_text(encoding="utf-8"))
    baseline_files = baseline_doc.get("files", {})
    regressions, improvements = check_against_baseline(summary, baseline_files, scanned_rels)
    passed = len(regressions) == 0

    if args.json:
        print(json.dumps({
            "mode": "baseline-ratchet",
            "files_scanned": len(files),
            "totals": totals,
            "regressions": regressions,
            "improvements": improvements,
            "pass": passed,
        }, indent=2))
    else:
        print(f"[ui-redline-gate] mode=baseline-ratchet files={len(files)} totals={totals}")
        for imp in improvements[:20]:
            print(f"  [IMPROVED] {imp}")
        for reg in regressions[:50]:
            print(f"  [REGRESSION] {reg}")
        print("[ui-redline-gate] " + ("PASS" if passed else "FAIL"))
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())

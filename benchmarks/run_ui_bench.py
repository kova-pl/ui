#!/usr/bin/env python3
"""Build standalone UI suites once and compare isolated process rounds."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import statistics
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
PREFIX = "UI_BENCH_JSON "
FIELDS = ("total_ms", "p50_us", "p99_us", "p999_us", "ops_per_sec", "peak_rss_bytes")


def select_suites(request):
    available = {}
    for path in sorted(HERE.glob("u[1-7]_*.kova")):
        key = path.stem[:2]
        if key in available:
            raise ValueError(f"ambiguous {key}: {available[key].name}, {path.name}")
        available[key] = path
    keys = list(available) if request is None else [s.strip() for s in request.split(",")]
    if not keys:
        raise ValueError("no u1..u7 suites found")
    if len(set(keys)) != len(keys):
        raise ValueError("duplicate suite in --suites")
    for key in keys:
        if key not in available:
            raise ValueError(f"suite {key!r} unavailable (found {', '.join(available)})")
    return [available[key] for key in keys]


def execute(command):
    env = dict(os.environ, LC_ALL="C")
    result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True,
                            env=env, timeout=290)
    if result.returncode:
        tail = (result.stdout + result.stderr).splitlines()[-80:]
        raise ValueError(f"{command} exited {result.returncode}\n" + "\n".join(tail))
    return result


def measure(command):
    if sys.platform == "darwin":
        option, pattern, multiplier = "-l", r"(\d+)\s+maximum resident set size", 1
    elif sys.platform.startswith("linux"):
        option, pattern, multiplier = "-v", r"Maximum resident set size \(kbytes\):\s*(\d+)", 1024
    else:
        raise ValueError("RSS measurement requires macOS or Linux")
    result = execute(["/usr/bin/time", option, *command])
    match = re.search(pattern, result.stderr)
    if not match:
        raise ValueError("missing peak RSS from /usr/bin/time")
    return result.stdout, int(match[1]) * multiplier


def parse_summary(stdout, key, scale):
    lines = [line[len(PREFIX):] for line in stdout.splitlines() if line.startswith(PREFIX)]
    if len(lines) != 1:
        raise ValueError(f"{key}: expected one summary, found {len(lines)}")
    row = json.loads(lines[0])
    if not isinstance(row, dict) or not re.fullmatch(key + r"[-a-z0-9_]*", str(row.get("suite"))):
        raise ValueError(f"{key}: incorrect suite identity")
    if row.get("scale") != scale or not isinstance(row.get("metrics"), dict):
        raise ValueError(f"{key}: invalid scale or metrics")
    checksum = row.get("checksum")
    if type(checksum) is not int or not 0 < checksum < 2**64:
        raise ValueError(f"{key}: expected a nonzero uint64 checksum")
    for field in FIELDS[:-1]:
        value = row.get(field)
        if type(value) not in (int, float) or not math.isfinite(value) or value < 0:
            raise ValueError(f"{key}: invalid {field}")
    return row


def aggregate(rows):
    stats = {}
    for field in FIELDS:
        values = [row[field] for row in rows]
        stats[field] = dict(median=statistics.median(values), min=min(values), max=max(values))
    return stats


def run_suite(path, opts, work):
    key = path.stem[:2]
    source = str(path.relative_to(ROOT))
    if opts.sanitize_mem:
        command = [opts.kova_bin, "run", "--sanitize=mem", source, "--"]
        artifact = path
    else:
        artifact = work / key
        execute([opts.kova_bin, "build", "--release", source, "-o", str(artifact)])
        command = [str(artifact)]
    digest = hashlib.sha256(artifact.read_bytes()).hexdigest()
    rows = []
    for number in range(1, opts.rounds + 1):
        stdout, rss = measure([*command, "--scale", opts.scale])
        row = parse_summary(stdout, key, opts.scale)
        if rows and row["suite"] != rows[0]["suite"]:
            raise ValueError(f"{key}: suite identity changed at round {number}")
        if rows and row["checksum"] != rows[0]["checksum"]:
            raise ValueError(f"{key} round {number}: checksum mismatch "
                             f"{row['checksum']} != {rows[0]['checksum']}")
        rows.append(dict(row, round=number, peak_rss_bytes=rss))
    return dict(suite=rows[0]["suite"], checksum=rows[0]["checksum"], source=source,
                artifact_sha256=digest, rounds=rows, stats=aggregate(rows))


def markdown(report):
    unit = "round" if report["rounds"] == 1 else "rounds"
    lines = [
        f"# UI benchmarks — {report['scale']} ({report['mode']}, {report['rounds']} {unit})",
        "", f"Revision `{report['revision']}`. {report['origin']}", "",
        "| Suite | Median ms | Min ms | Max ms | p50 µs | p99 µs | p999 µs | Ops/s | Peak MiB | Checksum |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for suite in report["suites"]:
        stats = suite["stats"]
        total = stats["total_ms"]
        values = [total["median"], total["min"], total["max"]]
        values.extend(stats[k]["median"] for k in FIELDS[1:-1])
        values.append(stats["peak_rss_bytes"]["max"] / 2**20)
        cells = " | ".join(f"{value:.3f}" for value in values)
        lines.append(f"| {suite['suite']} | {cells} | `{suite['checksum']}` |")
    lines.extend(["", "## SHA-256", ""])
    for suite in report["suites"]:
        lines.append(f"- {suite['suite']} `{suite['artifact_sha256']}`")
    return "\n".join(lines) + "\n"


def benchstat(report):
    lines = []
    for suite in report["suites"]:
        for row in suite["rounds"]:
            name = f"BenchmarkUI/{suite['suite']}/{report['scale']}/{report['mode']}"
            lines.append(f"{name} 1 {row['total_ms'] * 1e6:.3f} ns/op "
                         f"{row['peak_rss_bytes']} peak-RSS-bytes")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kova-bin", default=os.getenv("KOVA_BIN") or "kova")
    parser.add_argument("--suites", help="comma-separated IDs, e.g. u5,u7")
    parser.add_argument("--scale", choices=["smoke", "default"], default="default")
    parser.add_argument("--rounds", type=int)
    parser.add_argument("--sanitize-mem", action="store_true")
    for flag in ("--out-json", "--out-md", "--benchstat-out"):
        parser.add_argument(flag, type=Path)
    opts = parser.parse_args()
    if opts.rounds is None:
        opts.rounds = 1 if opts.scale == "smoke" else 3
    if opts.rounds < 1:
        parser.error("--rounds must be positive")
    if os.sep in opts.kova_bin:
        opts.kova_bin = str(Path(opts.kova_bin).expanduser().resolve())
    paths = select_suites(opts.suites)
    try:
        revision = execute(["git", "rev-parse", "HEAD"]).stdout.strip()
    except (OSError, ValueError):
        revision = "unknown"
    mode = "sanitize-mem" if opts.sanitize_mem else "release"
    origin = ("Suite timers and process peak RSS. Sanitized RSS includes compilation. "
              "Digests identify source files." if opts.sanitize_mem else
              "Suite timers and process peak RSS. Digests identify release binaries.")
    with tempfile.TemporaryDirectory(prefix="ui-bench-") as directory:
        suites = [run_suite(path, opts, Path(directory)) for path in paths]
    report = dict(scale=opts.scale, rounds=opts.rounds, mode=mode, revision=revision,
                  origin=origin, suites=suites)
    table = markdown(report)
    if opts.out_json:
        opts.out_json.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    if opts.out_md:
        opts.out_md.write_text(table, encoding="utf-8")
    if opts.benchstat_out:
        opts.benchstat_out.write_text(benchstat(report), encoding="utf-8")
    print(table, end="")


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, subprocess.TimeoutExpired) as error:
        sys.exit(f"UI benchmark failed: {error}")

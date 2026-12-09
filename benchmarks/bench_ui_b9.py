#!/usr/bin/env python3
"""Run the B9 SSR and 50-package Fast Refresh benchmark."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys


def find_build_bench(build_dir: Path) -> Path | None:
    for directory in (build_dir / "benchmarks", build_dir):
        for name in ("kova_ui_b9_bench", "kova_ui_b9_bench.exe"):
            candidate = directory / name
            if candidate.is_file():
                return candidate
    return None


def discover_bench() -> Path | None:
    build_dir = os.environ.get("BUILD_DIR")
    if build_dir:
        return find_build_bench(Path(build_dir))
    configured = os.environ.get("KOVA_UI_BENCH")
    if configured:
        return Path(configured)
    executable = shutil.which("kova_ui_b9_bench")
    if executable:
        return Path(executable)
    return find_build_bench(Path(__file__).resolve().parents[1] / "build")


def format_metric(value: float, unit: str) -> str:
    if value >= 1000:
        return f"{value:,.1f} {unit}"
    return f"{value:,.3f} {unit}"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin", "--bench", type=Path, help="Path to kova_ui_b9_bench")
    parser.add_argument("--iterations", type=int, default=301, help="Measured SSR renders")
    parser.add_argument("--warmup", type=int, default=64, help="Warmup SSR renders")
    parser.add_argument("--refresh-iterations", type=int, default=21,
                        help="Measured incremental refreshes")
    parser.add_argument("--packages", type=int, default=50)
    parser.add_argument("--ssr-budget-us", type=float)
    parser.add_argument("--refresh-budget-ms", type=float)
    parser.add_argument("--smoke", action="store_true", help="Use the short CTest workload")
    parser.add_argument("--no-check", action="store_true",
                        help="Report budgets without failing when they are exceeded")
    parser.add_argument("--json", action="store_true", help="Print the raw benchmark JSON")
    args = parser.parse_args()

    bench = args.bin or discover_bench()
    if not bench or not bench.is_file():
        parser.error("cannot find kova_ui_b9_bench; pass --bin or set BUILD_DIR")

    command = [str(bench.resolve()), "--json"]
    if args.smoke:
        command.append("--smoke")
    else:
        command += ["--iterations", str(args.iterations), "--warmup", str(args.warmup),
                    "--refresh-iterations", str(args.refresh_iterations)]
    command += ["--packages", str(args.packages)]
    if args.ssr_budget_us is not None:
        command += ["--ssr-budget-us", str(args.ssr_budget_us)]
    if args.refresh_budget_ms is not None:
        command += ["--refresh-budget-ms", str(args.refresh_budget_ms)]

    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        print(result.stderr or result.stdout, file=sys.stderr)
        return result.returncode
    try:
        report = json.loads(result.stdout)
    except json.JSONDecodeError as error:
        print(f"invalid benchmark JSON: {error}\n{result.stdout}", file=sys.stderr)
        return 2

    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        ssr = report["ssr"]
        refresh = report["fast_refresh"]
        print("B9 UI benchmark")
        print(
            f"  SSR: {ssr['nodes']:,} dynamic nodes, {ssr['output_bytes']:,} bytes, "
            f"{ssr['throughput_renders_per_second']:,.1f} renders/s, "
            f"P50 {format_metric(ssr['p50_us'], 'us')}, "
            f"P95 {format_metric(ssr['p95_us'], 'us')}"
        )
        print(
            f"  Fast Refresh: {refresh['packages']} packages, {refresh['path']}, "
            f"{refresh['lowering']}, "
            f"{refresh['throughput_refreshes_per_second']:,.1f} refreshes/s, "
            f"P50 {format_metric(refresh['p50_ms'], 'ms')}, "
            f"P95 {format_metric(refresh['p95_ms'], 'ms')}, "
            f"{refresh['views_rebuilt']} view rebuilt / {refresh['cache_hits']} cache hits"
        )
        print(f"  Budgets: {'PASS' if report['pass'] else 'FAIL'}")

    if not args.no_check and not report["pass"]:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

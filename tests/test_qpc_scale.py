#!/usr/bin/env python3
"""Native C unit tests for Windows QPC ticks-to-nanoseconds scaling in src/pal/sys_pal.c."""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

INT64_MAX = (1 << 63) - 1
INT64_MIN = -(1 << 63)
UINT64_MAX = (1 << 64) - 1
NS_PER_SEC = 1_000_000_000

REPO_ROOT = Path(__file__).resolve().parent.parent
SYS_PAL_C = REPO_ROOT / "src" / "pal" / "sys_pal.c"
INCLUDE_DIR = REPO_ROOT / "include"
PAL_DIR = REPO_ROOT / "src" / "pal"

HARNESS_C = r"""
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#define KOVA_PAL_TEST_QPC_SCALE 1
#include "sys_pal.c"

int main(void) {
    long long ticks = 0, freq = 0;
    while (scanf("%lld %lld", &ticks, &freq) == 2) {
        int64_t ns = pal_qpc_ticks_to_ns((int64_t)ticks, (int64_t)freq);
        printf("%lld\n", (long long)ns);
    }
    return 0;
}
"""


def ref_qpc_ticks_to_ns(ticks: int, freq: int) -> int:
    if ticks <= 0 or freq <= 0:
        return 0
    exact = (ticks * NS_PER_SEC) // freq
    return INT64_MAX if exact > INT64_MAX else exact


def find_c_compiler() -> tuple[str, bool]:
    """Return (compiler_path, is_msvc_style)."""
    env_cc = os.environ.get("CC")
    candidates: list[str] = []
    if env_cc:
        candidates.append(env_cc)
    if sys.platform == "win32":
        candidates.extend(["cl", "clang-cl", "clang", "gcc", "cc"])
    else:
        candidates.extend(["cc", "clang", "gcc"])

    for cand in candidates:
        resolved = shutil.which(cand)
        if resolved:
            name = Path(resolved).stem.lower()
            is_msvc = name in ("cl", "clang-cl")
            return resolved, is_msvc
    raise RuntimeError(f"No C compiler found (tried: {', '.join(candidates)})")


def compile_harness(tmpdir: Path) -> Path:
    harness_c = tmpdir / "test_qpc_scale_harness.c"
    harness_c.write_text(HARNESS_C, encoding="utf-8")
    exe_name = "test_qpc_scale_harness.exe" if sys.platform == "win32" else "test_qpc_scale_harness"
    exe_path = tmpdir / exe_name

    compiler, is_msvc = find_c_compiler()
    if is_msvc:
        cmd = [
            compiler,
            "/nologo",
            "/std:c11",
            "/W3",
            "/DKOVA_PAL_TEST_QPC_SCALE=1",
            f"/I{INCLUDE_DIR}",
            f"/I{PAL_DIR}",
            str(harness_c),
            f"/Fe:{exe_path}",
            "ws2_32.lib",
        ]
    else:
        cmd = [
            compiler,
            "-std=c11",
            "-O2",
            "-DKOVA_PAL_TEST_QPC_SCALE=1",
            f"-I{INCLUDE_DIR}",
            f"-I{PAL_DIR}",
            str(harness_c),
            "-o",
            str(exe_path),
        ]
        if sys.platform == "win32":
            cmd.append("-lws2_32")

    proc = subprocess.run(cmd, cwd=str(tmpdir), capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(
            f"Failed to compile QPC test harness:\n"
            f"cmd: {' '.join(cmd)}\nstdout:\n{proc.stdout}\nstderr:\n{proc.stderr}"
        )
    return exe_path


def build_test_cases() -> list[tuple[int, int]]:
    cases: list[tuple[int, int]] = []

    # 1. Zero ticks and invalid / non-positive inputs.
    for freq in (0, -1, -10_000_000, INT64_MIN, 1, 1_000_000, 10_000_000, INT64_MAX):
        cases.append((0, freq))
    for ticks in (1, 12345, INT64_MAX, -1, INT64_MIN):
        cases.append((ticks, 0))
        cases.append((ticks, -1))
        cases.append((ticks, INT64_MIN))
    for freq in (1, 1_000_000, 10_000_000, 3_579_545, INT64_MAX):
        cases.append((-1, freq))
        cases.append((-1_000_000_000, freq))
        cases.append((INT64_MIN, freq))

    # 2. Standard (1 MHz, 10 MHz) and non-dividing / prime / high frequencies.
    freqs = [
        1,
        3,
        7,
        1_000,
        1_000_000,       # 1 MHz
        3_000_000,       # 3 MHz (non-dividing)
        3_579_545,       # NTSC / ACPI PM timer
        10_000_000,      # 10 MHz (standard Windows QPC)
        14_318_180,      # 4x NTSC
        24_000_000,      # 24 MHz
        25_000_000,      # 25 MHz
        100_000_000,     # 100 MHz
        999_999_937,     # prime < 1 GHz
        1_000_000_000,   # 1 GHz
        1_000_000_007,   # prime > 1 GHz
        3_000_000_000,   # 3 GHz
        20_000_000_000,  # 20 GHz (exceeds UINT64_MAX / 1e9 remainder threshold)
        100_000_000_000, # 100 GHz
        1 << 50,         # very high frequency
        INT64_MAX - 1,
        INT64_MAX,
    ]

    raw_signed_overflow = INT64_MAX // NS_PER_SEC    # 9_223_372_036
    raw_unsigned_overflow = UINT64_MAX // NS_PER_SEC # 18_446_744_073

    uptimes_sec = [
        0,
        1,
        60,
        922,
        923,
        3600,
        86_400,              # 1 day
        30 * 86_400,         # 30 days
        365 * 86_400,        # 1 year
        10 * 365 * 86_400,   # 10 years
        100 * 365 * 86_400,  # 100 years
        290 * 365 * 86_400,  # ~290 years (near INT64_MAX ns ~292.47 years)
    ]

    for freq in freqs:
        tick_candidates = {
            0,
            1,
            2,
            freq - 1 if freq > 1 else 1,
            freq,
            freq + 1 if freq < INT64_MAX else INT64_MAX,
            INT64_MAX - 1,
            INT64_MAX,
        }

        # Around raw `ticks * 10^9` signed overflow boundary.
        for delta in (-2, -1, 0, 1, 2):
            v = raw_signed_overflow + delta
            if 0 <= v <= INT64_MAX:
                tick_candidates.add(v)

        # Around `rem * 10^9` unsigned 64-bit overflow boundary.
        for delta in (-2, -1, 0, 1, 2):
            v = raw_unsigned_overflow + delta
            if 0 <= v <= INT64_MAX:
                tick_candidates.add(v)

        # Long uptime ticks.
        for sec in uptimes_sec:
            t = sec * freq
            if t <= INT64_MAX:
                tick_candidates.add(t)
                if t > 0:
                    tick_candidates.add(t - 1)
                if t < INT64_MAX:
                    tick_candidates.add(t + 1)

        # Exact representability boundary where exact ns crosses INT64_MAX.
        boundary = (INT64_MAX * freq) // NS_PER_SEC
        for delta in (-3, -2, -1, 0, 1, 2, 3):
            v = boundary + delta
            if 0 <= v <= INT64_MAX:
                tick_candidates.add(v)

        # Whole-seconds boundary (`whole_sec == INT64_MAX // 10^9`) with varying remainders.
        if raw_signed_overflow <= INT64_MAX // freq:
            base = raw_signed_overflow * freq
            for frac_num in (0, 1, 854_775_806, 854_775_807, 854_775_808, 999_999_999):
                rem = (frac_num * freq) // NS_PER_SEC
                for d in (-1, 0, 1):
                    v = base + rem + d
                    if 0 <= v <= INT64_MAX:
                        tick_candidates.add(v)

        for t in sorted(tick_candidates):
            cases.append((t, freq))

    return cases


def verify_source_guards() -> None:
    src = SYS_PAL_C.read_text(encoding="utf-8")
    assert "now.QuadPart * 1000000000LL" not in src, "Found raw signed overflow multiplication in sys_pal.c"
    assert "if (!QueryPerformanceFrequency(&freq) || !QueryPerformanceCounter(&now)) return 0;" in src, (
        "Missing QueryPerformanceFrequency/QueryPerformanceCounter failure guard in sys_pal.c"
    )
    assert "pal_qpc_ticks_to_ns(" in src, "Missing extracted pal_qpc_ticks_to_ns helper in sys_pal.c"


def main() -> int:
    verify_source_guards()
    cases = build_test_cases()

    with tempfile.TemporaryDirectory(prefix="kova_qpc_scale_") as td:
        exe = compile_harness(Path(td))
        stdin_payload = "".join(f"{t} {f}\n" for t, f in cases)
        proc = subprocess.run(
            [str(exe)],
            input=stdin_payload,
            capture_output=True,
            text=True,
            check=True,
        )

    lines = proc.stdout.strip().splitlines()
    if len(lines) != len(cases):
        raise AssertionError(f"Output line count mismatch: got {len(lines)}, expected {len(cases)}")

    per_freq_results: dict[int, list[tuple[int, int]]] = {}
    for (ticks, freq), out_line in zip(cases, lines):
        actual = int(out_line)
        expected = ref_qpc_ticks_to_ns(ticks, freq)
        if actual != expected:
            raise AssertionError(
                f"Mismatch for ticks={ticks}, freq={freq}: actual={actual}, expected={expected}"
            )
        if freq > 0 and ticks >= 0:
            per_freq_results.setdefault(freq, []).append((ticks, actual))

    # Verify monotonicity for every valid frequency.
    for freq, pairs in per_freq_results.items():
        pairs.sort(key=lambda item: item[0])
        for (t0, ns0), (t1, ns1) in zip(pairs, pairs[1:]):
            if ns1 < ns0:
                raise AssertionError(
                    f"Monotonicity violated for freq={freq}: ticks {t0}->{t1} gave ns {ns0}->{ns1}"
                )

    print(f"PASS: verified {len(cases)} QPC scaling cases across {len(per_freq_results)} valid frequencies.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

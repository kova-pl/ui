#!/usr/bin/env python3
"""KOV-1718 Native/Headless Data-Dense Public API Contract & Acceptance Harness.

Verifies:
1. Frozen Host ABI SHA-256 (`include/kova/ffi/kova_ui_host_abi.h`).
2. `x/ui/surfaces/types.kova` is installed by `mod.kova` desktop-sdk, exports all KOV-1718
   data-dense symbols, and contains zero SQL/DB-driver/credential leaks.
3. An isolated downstream consumer importing ONLY `x.ui.surfaces.types` compiles and passes
   1M-row 2D grid, 10k-object lazy tree, Property/JSON/Hex inspector, DBX + generic consumer
   checks, memory budget bounds, and 120Hz P99 latency targets.
"""

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HOST_ABI_HEADER = ROOT / "include/kova/ffi/kova_ui_host_abi.h"
EXPECTED_HOST_ABI_SHA256 = "ebdd1dfb68cebe7ec2d2c67bccedd1a231ed203d8b6ce679e9ea57c8d354d702"
SURFACE_TYPES = ROOT / "x/ui/surfaces/types.kova"
ACCEPTANCE_TEST = ROOT / "tests/pure_kova/test_kov1718_data_dense_acceptance.kova"
MOD_KOVA = ROOT / "mod.kova"

REQUIRED_PUBLIC_SYMBOLS = {
    "DATA_DENSE_VAX_MAX_NODES",
    "RowKey",
    "ColumnKey",
    "ColumnPin",
    "DataGridColumnSpec",
    "DataDenseError",
    "DataBudgetConfig",
    "DataBudgetStats",
    "RowViewToken",
    "DataRowRecord",
    "DataWindowStore",
    "GridViewport2D",
    "GridWindow2D",
    "CellCoord",
    "CellRange",
    "GridNavKey",
    "ImeEditPhase",
    "EditIntent",
    "ValidationStatus",
    "ValidationOutcome",
    "DataGridState",
    "TreeNodeKey",
    "LazyTreeNode",
    "TreeNavKey",
    "LazyTreeState",
    "InspectorMode",
    "InspectorProperty",
    "HexDumpRow",
    "InspectorSurfaceState",
}

FORBIDDEN_DB_LEAKS = re.compile(
    r"\b(?:SELECT|INSERT|UPDATE|DELETE|sqlite|postgres|postgresql|mysql|jdbc|odbc|password|credential)\b",
    re.IGNORECASE,
)


def audit_contract() -> None:
    actual_sha = hashlib.sha256(HOST_ABI_HEADER.read_bytes()).hexdigest()
    assert actual_sha == EXPECTED_HOST_ABI_SHA256, (
        f"Host ABI SHA-256 mismatch: {actual_sha} != {EXPECTED_HOST_ABI_SHA256}"
    )

    mod_text = MOD_KOVA.read_text(encoding="utf-8")
    assert 'b.path("x/ui/surfaces/types.kova")' in mod_text, (
        "x/ui/surfaces/types.kova must be installed by mod.kova desktop-sdk"
    )

    src = SURFACE_TYPES.read_text(encoding="utf-8")
    pubs = set(re.findall(r"^pub\s+(?:struct|enum|fn|type|const|trait)\s+(\w+)", src, re.M))
    missing = REQUIRED_PUBLIC_SYMBOLS - pubs
    assert not missing, f"Missing KOV-1718 public symbols in {SURFACE_TYPES}: {sorted(missing)}"

    # Strip comments before checking for forbidden DB/SQL/credential identifiers in code.
    code_only = re.sub(r"//[^\n]*|/\*.*?\*/", " ", src, flags=re.S)
    leak = FORBIDDEN_DB_LEAKS.search(code_only)
    assert leak is None, f"Forbidden DB/SQL/credential leak in UI SDK: {leak.group(0)}"

    test_src = ACCEPTANCE_TEST.read_text(encoding="utf-8")
    test_code = re.sub(r"//[^\n]*|/\*.*?\*/", " ", test_src, flags=re.S)
    test_leak = FORBIDDEN_DB_LEAKS.search(test_code)
    assert test_leak is None, f"Forbidden DB/SQL/credential leak in SQL-free mock consumer: {test_leak.group(0)}"
    print(f"[contract] PASS ({len(REQUIRED_PUBLIC_SYMBOLS)} KOV-1718 public symbols, ABI frozen, 0 DB/SQL leaks)")


def run_isolated_consumer(compiler: str, release: bool) -> None:
    # Stage sources on /dev/shm when available so musl/overlayfs /tmp never returns 0-byte reads.
    src_base = Path("/dev/shm") if Path("/dev/shm").is_dir() and os.access("/dev/shm", os.W_OK) else None
    with tempfile.TemporaryDirectory(prefix="kov1718_src_", dir=src_base) as src_tmp, \
         tempfile.TemporaryDirectory(prefix="kov1718_exec_") as exec_tmp:
        stage = Path(src_tmp)
        (stage / "x/ui/surfaces").mkdir(parents=True)
        shutil.copyfile(SURFACE_TYPES, stage / "x/ui/surfaces/types.kova")
        shutil.copyfile(ACCEPTANCE_TEST, stage / "consumer_main.kova")

        bin_out = Path(exec_tmp) / "kov1718_consumer"
        env = dict(os.environ)
        env["HOME"] = str(stage / "home")
        (stage / "home").mkdir(exist_ok=True)
        env["TMPDIR"] = exec_tmp
        env["KEEL_NO_CACHE"] = "1"

        cmd = [compiler, "build"]
        if release:
            cmd.append("--release")
        cmd.extend(["consumer_main.kova", "-o", str(bin_out)])
        subprocess.run(cmd, cwd=stage, env=env, check=True, timeout=180)
        res = subprocess.run([str(bin_out)], cwd=exec_tmp, env=env, check=True,
                             stdout=subprocess.PIPE, text=True, timeout=120)
        out = res.stdout.strip()
        print(out)

        for marker in (
            "dbx_1m_grid_acceptance PASS",
            "lazy_tree_10k_and_inspector PASS",
            "generic_telemetry_consumer PASS",
            "kov1718_data_dense_acceptance PASS",
        ):
            assert marker in out, f"Missing expected marker: {marker}"

        for bench_key in ("BENCH_1M_SCROLL_US", "BENCH_VAX_2D_US", "BENCH_10K_TREE_US"):
            m = re.search(rf"{bench_key}\s+p50=(\d+)\s+p95=(\d+)\s+p99=(\d+)", out)
            assert m is not None, f"Missing benchmark line {bench_key}"
            p99 = int(m.group(3))
            assert p99 < 8333, f"{bench_key} p99={p99}us exceeds 120Hz budget (8333us)"

        mem_m = re.search(
            r"MEMORY_BUDGET\s+high_water_rows=(\d+)/(\d+)\s+high_water_bytes=(\d+)/(\d+)\s+evictions=(\d+)",
            out,
        )
        assert mem_m is not None, "Missing MEMORY_BUDGET line"
        hw_r, max_r, hw_b, max_b, ev = map(int, mem_m.groups())
        assert hw_r <= max_r and hw_b <= max_b and ev > 0, (hw_r, max_r, hw_b, max_b, ev)
        print("[isolated-consumer] PASS (120Hz P99 budget & row/byte memory caps verified)")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", default=os.environ.get("KOVA_BIN", "kova"))
    parser.add_argument("--debug", action="store_true", help="Compile in debug (-O0) instead of --release")
    args = parser.parse_args()
    audit_contract()
    run_isolated_consumer(args.compiler, release=not args.debug)


if __name__ == "__main__":
    main()

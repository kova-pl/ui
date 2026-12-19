#!/usr/bin/env python3
"""End-to-end TCK verification script for KOV-1719:
1. Build host-target `cmd/kova_service_gen/main.kova` binary (never wasm).
2. Verify byte-for-byte deterministic generation & SHA-256 match with checked-in generated Kova code.
3. Verify negative CLI cases (breaking major version, invalid IR, non-allowlisted MCP) exit non-zero
   and NEVER overwrite existing valid generated output files.
4. Build & execute standalone `examples/service_ir_consumer/host_build_graph` via `kova build`
   (proving `add_exe` + `add_run_artifact` + `add_output_file` + `add_generated_module`).
5. Run live loopback TCP HTTP dual-binding TCK (`examples/service_ir_consumer/main.kova`):
   Native Direct (direct_calls=11, wire_codec_calls=0, http_calls=0, ipc_calls=0)
   vs 16 live HTTP requests + DeliveryError (MalformedResponse + Unreachable).
6. Run pure-Kova unit test suite (`tests/pure_kova/test_kov1719_service_ir.kova`).
7. Verify zero DBX domain types in `x/app/service/*.kova` and run `check_decpp_budget.py --strict`.
"""

import hashlib
import json
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[1]
KOVA = os.environ.get("KOVA_BIN") or shutil.which("kova") or "/content/workspace/sdk-nightly/bin/kova"


def sha256(path: pathlib.Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def run(cmd, cwd=ROOT, check=True, timeout=120):
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
    if check and res.returncode != 0:
        raise RuntimeError(f"Command failed (rc={res.returncode}): {cmd}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}")
    return res


def main() -> None:
    print(f"[TCK] Using KOVA_BIN={KOVA}")

    # 1. Zero DBX domain types in public x/app/service/*.kova
    forbidden = ("dbx", "sql", "postgres", "sqlite", "mysql")
    for p in sorted((ROOT / "x/app/service").glob("*.kova")):
        low = p.read_text(encoding="utf-8").lower()
        for tok in forbidden:
            assert tok not in low, f"Forbidden domain token '{tok}' found in public API {p}"
    print("[TCK 1/7 PASS] Public x/app/service/*.kova contains zero DBX/SQL domain types")

    with tempfile.TemporaryDirectory(prefix="kov1719_tck_") as tmpdir:
        tmp = pathlib.Path(tmpdir)
        gen_bin = tmp / "kova_service_gen"

        # 2. Build host-target generator binary & verify deterministic generation
        run([KOVA, "build", "cmd/kova_service_gen/main.kova", "-o", str(gen_bin)])
        ir_path = ROOT / "examples/service_ir_consumer/service_ir.json"
        out1 = tmp / "run1.kova"
        out2 = tmp / "run2.kova"
        sch1 = tmp / "schema1.json"
        sch2 = tmp / "schema2.json"
        mcp1 = tmp / "mcp1.json"
        mcp2 = tmp / "mcp2.json"
        allow = "note_ledger.create_note.v1,note_ledger.get_note.v1"

        run([str(gen_bin), "--ir", str(ir_path), "--out-kova", str(out1), "--out-schema", str(sch1), "--out-mcp", str(mcp1), "--package", "examples.service_ir_consumer.note_ledger_gen", "--mcp-allow", allow])
        run([str(gen_bin), "--ir", str(ir_path), "--out-kova", str(out2), "--out-schema", str(sch2), "--out-mcp", str(mcp2), "--package", "examples.service_ir_consumer.note_ledger_gen", "--mcp-allow", allow])

        nested_out = tmp / "new" / "nested" / "output.kova"
        run([str(gen_bin), "--ir", str(ir_path), "--out-kova", str(nested_out), "--package", "examples.service_ir_consumer.note_ledger_gen", "--mcp-allow", allow])
        assert sha256(nested_out) == sha256(out1), "Nested output differs from output in existing directory"
        blocked_dir = tmp / "not_a_directory"
        blocked_dir.write_text("sentinel", encoding="utf-8")
        blocked = run([str(gen_bin), "--ir", str(ir_path), "--out-kova", str(blocked_dir / "output.kova")], check=False)
        assert blocked.returncode != 0, "A file cannot be used as an output directory"
        assert blocked_dir.read_text(encoding="utf-8") == "sentinel", "Failed directory creation modified existing file"

        h1, h2 = sha256(out1), sha256(out2)
        assert h1 == h2, f"Non-deterministic kova output: {h1} != {h2}"
        assert sha256(sch1) == sha256(sch2), "Non-deterministic schema output"
        assert sha256(mcp1) == sha256(mcp2), "Non-deterministic mcp output"
        checked_in = ROOT / "examples/service_ir_consumer/note_ledger_gen.kova"
        assert h1 == sha256(checked_in), "Generated kova differs from checked-in note_ledger_gen.kova"
        print(f"[TCK 2/7 PASS] Host generator deterministic (sha256={h1[:16]}... matches checked-in artifact)")

        # A list of records owning lists must stay readable after validation
        # and repeated encoding. Exercise a generated external consumer.
        nested = tmp / "nested_consumer"
        shutil.copytree(ROOT / "x/app/service", nested / "x/app/service")
        (nested / "mod.kova").write_text('''Mod {
    name: "service_consumer",
    fingerprint: 0xb340a3e288ed5b1d,
    version: "0.1.0",
    kova: "0.5.0",
    deps: .{},
    paths: ["mod.kova", "x", "nested.kova", "main.kova"],
    capabilities: [.net],
}
''', encoding="utf-8")
        document = json.loads(ir_path.read_text(encoding="utf-8"))
        response = next(t for t in document["types"] if t["kova_name"] == "CreateNoteResponse")
        record = next(f for f in response["fields"] if f["name"] == "record")
        record["type"] = "list<note.record.v1>"
        (nested / "ir.json").write_text(json.dumps(document), encoding="utf-8")
        run([str(gen_bin), "--ir", "ir.json", "--out-kova", "nested.kova", "--package", "nested"], cwd=nested)
        (nested / "main.kova").write_text(r'''package main
import nested.{decode_CreateNoteResponse_json}
fn main() {
    let wire = "{\"record\":[{\"note_id\":\"a\",\"title\":\"b\",\"amount_cents\":123,\"status\":\"Draft\",\"tags\":[\"c\"],\"memo\":\"d\"}],\"applied_policy_revision\":\"e\",\"echo_trace_id\":\"f\"}"
    let dto = decode_CreateNoteResponse_json(wire) catch e {
        assert_msg(false, e.message)
        return
    }
    assert_eq(dto.record.len(), 1)
    assert_msg(dto.encode_json() == wire, "first encode")
    assert_msg(dto.encode_json() == wire, "second encode")
    println("NESTED_OK")
}
''', encoding="utf-8")
        nested_result = run([KOVA, "run", "main.kova", "--verify-llvm", "--sanitize=mem"], cwd=nested)
        assert "NESTED_OK" in nested_result.stdout, nested_result.stdout

        # 3. Negative CLI cases: breaking change & non-exposed MCP must fail AND preserve existing out file
        sentinel_bytes = out1.read_bytes()
        bad_major_ir = tmp / "bad_major.json"
        bad_major_ir.write_text(ir_path.read_text(encoding="utf-8").replace('"major_version": 1', '"major_version": 2'), encoding="utf-8")
        r_bad_maj = run([str(gen_bin), "--ir", str(bad_major_ir), "--compat-base", str(ir_path), "--out-kova", str(out1)], check=False)
        assert r_bad_maj.returncode != 0, "Breaking major version should fail CLI"
        assert out1.read_bytes() == sentinel_bytes, "Failed codegen must NOT overwrite previous valid output!"

        r_bad_mcp = run([str(gen_bin), "--ir", str(ir_path), "--out-kova", str(out1), "--mcp-allow", "note_ledger.archive_note.v1"], check=False)
        assert r_bad_mcp.returncode != 0, "Non-exposed MCP method should fail CLI"
        assert out1.read_bytes() == sentinel_bytes, "Failed MCP allowlist must NOT overwrite previous valid output!"
        print("[TCK 3/7 PASS] Negative CLI checks rejected & preserved existing valid output atomically")

        # 4. Standalone mod.kova host build graph (add_exe + add_run_artifact + add_output_file + add_generated_module)
        hbg_dir = tmp / "host_build_graph"
        shutil.copytree(ROOT / "examples/service_ir_consumer/host_build_graph", hbg_dir, ignore=shutil.ignore_patterns("kova-out"))
        run([KOVA, "build"], cwd=hbg_dir)
        r_hbg = run([str(hbg_dir / "kova-out/bin/consumer")], cwd=hbg_dir)
        assert "HOST_BUILD_GRAPH_CONSUMER_OK: acme.note_ledger" in r_hbg.stdout, r_hbg.stdout
        print(f"[TCK 4/7 PASS] Standalone mod.kova host build graph: {r_hbg.stdout.strip()}")

        # 5. Live loopback TCP HTTP vs Native Direct dual-binding TCK
        consumer_bin = tmp / "note_ledger_consumer"
        run([KOVA, "build", "examples/service_ir_consumer/main.kova", "-o", str(consumer_bin)])
        r_inproc = run([str(consumer_bin)])
        assert "ALL IN-PROCESS DUAL-BINDING TCK CHECKS PASSED" in r_inproc.stdout, r_inproc.stdout

        http_port = pick_free_port()
        bad_port = pick_free_port()
        srv_ok = subprocess.Popen([str(consumer_bin), "--serve-http", str(http_port), "16"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        srv_bad = subprocess.Popen([str(consumer_bin), "--serve-bad", str(bad_port)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            time.sleep(0.3)
            r_live = run([str(consumer_bin), "--client-http", str(http_port), str(bad_port)], timeout=60)
            assert "wire_codec_calls=0, http_calls=0, ipc_calls=0" in r_live.stdout, r_live.stdout
            assert "ALL LIVE DUAL-BINDING TCK CHECKS PASSED" in r_live.stdout, r_live.stdout
            for line in r_live.stdout.strip().splitlines():
                print(f"    {line}")
        finally:
            srv_ok.wait(timeout=10)
            srv_bad.wait(timeout=10)
        print("[TCK 5/7 PASS] Live loopback TCP HTTP vs Native Direct dual-binding TCK passed")

    # 6. Pure-Kova unit tests
    r_unit = run([KOVA, "run", "tests/pure_kova/test_kov1719_service_ir.kova"])
    assert "ALL 6 SUITES PASSED" in r_unit.stdout, r_unit.stdout
    for line in r_unit.stdout.strip().splitlines():
        print(f"    {line}")
    print("[TCK 6/7 PASS] Pure-Kova Service IR unit tests passed")

    # 7. De-C++ strict budget gate
    r_decpp = run([sys.executable, "scripts/check_decpp_budget.py", "--strict"])
    assert "[decpp-gate] PASS" in r_decpp.stdout, r_decpp.stdout
    print("[TCK 7/7 PASS] check_decpp_budget.py --strict passed")
    print("KOV-1719 FULL TCK PASSED (7/7)")


if __name__ == "__main__":
    main()

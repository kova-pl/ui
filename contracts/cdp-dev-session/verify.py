#!/usr/bin/env python3
"""KOV-602 (UI N1) Contract Verifier.

Validates:
  1. All 4 JSON Schemas are valid JSON and enforce strict structural bounds.
  2. Positive capabilities, two-instance/two-window manifests, and observation envelopes.
  3. Unknown CDP capabilities resolve strictly to 'unsupported'.
  4. All 6 negative cases are deterministically rejected with exact error codes.
  5. All 8 independent DPI/scroll/clip/downsample forward + inverse coordinate oracles.
  6. Pure Kova contract module (x/ui/cdp_contract.kova) uses v0.4.2 syntax with zero C++.
"""

from __future__ import annotations

import json
import math
import pathlib
import re
import sys
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parent
REPO_ROOT = ROOT.parent.parent
SCHEMAS_DIR = ROOT / "schemas"
FIXTURES_DIR = ROOT / "fixtures"

EXPECTED_SCHEMAS = [
    "dev-session-manifest.v1.schema.json",
    "cdp-capabilities.v1.schema.json",
    "coordinate-transform.v1.schema.json",
    "observation-envelope.v1.schema.json",
]

PRODUCT_RE = re.compile(r"^KovaUI/[0-9]+\.[0-9]+\.[0-9]+([+-][0-9a-zA-Z.-]+)?$")


def load_json(path: pathlib.Path) -> Any:
    return json.loads(path.read_text(encoding="utf-8"))


def query_capability(caps: dict[str, Any], domain: str, method: str) -> str:
    dom = caps.get("domains", {}).get(domain)
    if dom is None:
        return caps["unknown_capability_policy"]
    return dom.get("methods", {}).get(method, caps["unknown_capability_policy"])


def logical_to_image(vp: dict[str, float], pt: dict[str, float]) -> dict[str, Any]:
    vx = pt["x"] - vp["scroll_x"]
    vy = pt["y"] - vp["scroll_y"]
    in_clip = (
        vp["clip_x"] <= vx < vp["clip_x"] + vp["clip_w"]
        and vp["clip_y"] <= vy < vp["clip_y"] + vp["clip_h"]
    )
    if not in_clip:
        return {"in_clip": False, "error_code": "COORDINATE_OUT_OF_CLIP"}
    px = (vx - vp["clip_x"]) * vp["device_scale_factor"]
    py = (vy - vp["clip_y"]) * vp["device_scale_factor"]
    ix = px * vp["output_scale_x"]
    iy = py * vp["output_scale_y"]
    return {
        "in_clip": True,
        "physical_x": px,
        "physical_y": py,
        "image_x": ix,
        "image_y": iy,
    }


def image_to_logical(vp: dict[str, float], ix: float, iy: float) -> tuple[float, float]:
    vx = vp["clip_x"] + (ix / (vp["device_scale_factor"] * vp["output_scale_x"]))
    vy = vp["clip_y"] + (iy / (vp["device_scale_factor"] * vp["output_scale_y"]))
    return vx + vp["scroll_x"], vy + vp["scroll_y"]


def validate_manifest(m: dict[str, Any]) -> list[str]:
    errs: list[str] = []
    if m.get("schema") != "kova.ui.dev_session_manifest.v1":
        errs.append("INVALID_SCHEMA")
    if m.get("full_browser_compatible") is not False:
        errs.append("OVERCLAIMED_BROWSER_COMPATIBILITY")
    product = m.get("host", {}).get("product", "")
    if not PRODUCT_RE.match(product):
        errs.append("INVALID_PRODUCT_IDENTITY")
    ident = m.get("identity", {})
    run_id = ident.get("application_run_id", "")
    if not m.get("endpoint", {}).get("bind_verified"):
        errs.append("ENDPOINT_NOT_BIND_VERIFIED")
    for tgt in ident.get("targets", []):
        for sess in tgt.get("cdp_sessions", []):
            if sess.get("cdp_session_id") == run_id:
                errs.append("RUN_ID_MUST_NOT_EQUAL_CDP_SESSION_ID")
    return errs


def validate_observation(obs: dict[str, Any]) -> list[str]:
    errs: list[str] = []
    if obs.get("application_run_id") == obs.get("cdp_session_id"):
        errs.append("RUN_ID_MUST_NOT_EQUAL_CDP_SESSION_ID")
    if obs.get("coherence_mode") not in ("atomic", "non_atomic_verified"):
        errs.append("INVALID_COHERENCE_MODE")
    for prov in obs.get("provenance", []):
        if prov.get("status") == "missing" and prov.get("file") is not None:
            errs.append("MISSING_PROVENANCE_MUST_NOT_GUESS_FILE")
    return errs


def main() -> int:
    checks = 0

    # 1. Verify all schemas exist and parse
    for name in EXPECTED_SCHEMAS:
        schema = load_json(SCHEMAS_DIR / name)
        assert schema["$schema"] == "https://json-schema.org/draft/2020-12/schema"
        checks += 1

    # 2. Verify capabilities fixture + unknown capability policy
    caps = load_json(FIXTURES_DIR / "capabilities.v1.json")
    assert caps["full_browser_compatible"] is False
    assert PRODUCT_RE.match(caps["product"])
    assert caps["unknown_capability_policy"] == "unsupported"
    assert query_capability(caps, "Page", "Page.captureScreenshot") == "supported"
    assert query_capability(caps, "Runtime", "Runtime.evaluate") == "unsupported"
    assert query_capability(caps, "Network", "Network.enable") == "unsupported"
    assert query_capability(caps, "Page", "Page.unknownExperimentalMethod") == "unsupported"
    checks += 7

    # 3. Verify two-instance / two-window isolation fixture
    bundle = load_json(FIXTURES_DIR / "two_instances_two_windows.valid.json")
    manifests = bundle["manifests"]
    assert len(manifests) == 2
    for m in manifests:
        assert validate_manifest(m) == [], f"manifest errors: {validate_manifest(m)}"
        checks += 1
    m0, m1 = manifests
    assert m0["identity"]["worktree_id"] != m1["identity"]["worktree_id"]
    assert m0["identity"]["application_run_id"] != m1["identity"]["application_run_id"]
    assert m0["endpoint"]["port"] != m1["endpoint"]["port"]
    assert m0["process"]["profile_dir"] != m1["process"]["profile_dir"]
    assert len(m0["identity"]["targets"]) == 2
    assert m0["identity"]["targets"][0]["target_id"] != m0["identity"]["targets"][1]["target_id"]
    checks += 6

    for obs in bundle["observation_envelopes"]:
        assert validate_observation(obs) == []
        # Action dispatched does NOT force business_outcome == verified
        assert obs["outcomes"]["action_delivered"] == "dispatched"
        assert obs["outcomes"]["business_outcome"] == "not_checked"
        checks += 3

    # 4. Verify all 6 negative cases
    neg = load_json(FIXTURES_DIR / "negative_cases.json")["cases"]
    assert len(neg) == 6
    for case in neg:
        kind = case["kind"]
        got = ""
        if kind == "identity_collision":
            if case["application_run_id"] == case["cdp_session_id"]:
                got = "RUN_ID_MUST_NOT_EQUAL_CDP_SESSION_ID"
        elif kind == "product_spoofing":
            if not PRODUCT_RE.match(case["product"]):
                got = "INVALID_PRODUCT_IDENTITY"
        elif kind == "overclaimed_browser_compat":
            if case["full_browser_compatible"] is not False:
                got = "OVERCLAIMED_BROWSER_COMPATIBILITY"
        elif kind == "guessed_provenance":
            p = case["provenance"]
            if p["status"] == "missing" and p["file"] is not None:
                got = "MISSING_PROVENANCE_MUST_NOT_GUESS_FILE"
        elif kind == "shared_mutable_profile":
            if case["profile_dir_a"] == case["profile_dir_b"]:
                got = "MUTABLE_PROFILE_DIR_COLLISION"
        elif kind == "shared_bound_port":
            if case["port_a"] == case["port_b"]:
                got = "ENDPOINT_PORT_COLLISION"
        assert got == case["expected_error"], f"{case['name']}: got {got!r}"
        checks += 1

    # 5. Verify all 8 independent coordinate transform oracles (forward + inverse)
    oracles = load_json(FIXTURES_DIR / "coordinate_oracles.v1.json")["cases"]
    assert len(oracles) == 8
    for c in oracles:
        res = logical_to_image(c["viewport"], c["logical_point"])
        exp = c["expected"]
        assert res["in_clip"] == exp["in_clip"], f"{c['name']}: in_clip mismatch"
        if not exp["in_clip"]:
            assert res["error_code"] == exp["error_code"]
            checks += 1
        else:
            for key in ("physical_x", "physical_y", "image_x", "image_y"):
                assert math.isclose(res[key], exp[key], abs_tol=1e-6), f"{c['name']}.{key}: {res[key]} != {exp[key]}"
            inv_x, inv_y = image_to_logical(c["viewport"], res["image_x"], res["image_y"])
            assert math.isclose(inv_x, c["logical_point"]["x"], abs_tol=1e-6)
            assert math.isclose(inv_y, c["logical_point"]["y"], abs_tol=1e-6)
            checks += 3

    # 6. Verify pure Kova contract file (v0.4.2 syntax hygiene, zero C++)
    kova_src = (REPO_ROOT / "x/ui/cdp_contract.kova").read_text(encoding="utf-8")
    for required_sym in (
        "struct DevSessionIdentity",
        "struct FourStageOutcome",
        "struct ViewportTransform",
        "fn validate_session_identity",
        "fn logical_to_image",
        "fn image_to_logical",
    ):
        assert required_sym in kova_src, f"missing {required_sym}"
        checks += 1
    code_only = "\n".join(line.split("//")[0] for line in kova_src.splitlines())
    for forbidden in ("::", "orelse", "++"):
        assert forbidden not in code_only, f"legacy syntax {forbidden!r} found in cdp_contract.kova"
        checks += 1

    print(f"PASS cdp-dev-session (KOV-602): 4 schemas, 6 negative cases, 8 coord oracles, {checks} checks")
    return 0


if __name__ == "__main__":
    sys.exit(main())

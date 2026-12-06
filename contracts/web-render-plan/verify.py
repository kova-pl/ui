#!/usr/bin/env python3
"""Verifier for KOV-706 (Web S1) RoutePlan, boundary stage, and host capability contract."""

from __future__ import annotations

import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
FIXTURE_PATH = ROOT / "contracts" / "web-render-plan" / "fixtures" / "route_plans.v1.json"
KOVA_PATH = ROOT / "x" / "ui" / "web" / "render_plan.kova"


def validate_plan(plan: dict) -> tuple[bool, str | None]:
    if not plan.get("build_id") or not plan.get("state_schema_hash") or not plan.get("view_template_id"):
        return False, "KS1_006"
    if plan["client_host"] == "native_desktop_or_mobile" and plan["mode"] != "spa":
        return False, "KS1_001"

    is_static = plan["adapter"] == "pure_static_storage"
    is_ssg = plan["mode"] == "ssg"
    is_public = plan["cache"]["visibility"] != "private_no_store"

    for b in plan.get("boundaries", []):
        is_island = b["stage"] == "deferred_island_boundary"
        if b.get("reads_request_cookies_or_auth"):
            if is_static and not b.get("dynamic_endpoint"):
                return False, "KS1_002"
            if is_public and not is_island:
                return False, "KS1_003"
        if is_ssg and not is_island and b.get("reads_wall_clock_or_unseeded_random"):
            if not plan.get("fixed_build_epoch_iso"):
                return False, "KS1_004"
        if is_island and is_ssg and not b.get("dynamic_endpoint"):
            return False, "KS1_005"
    return True, None


def verify_kova_hygiene(path: pathlib.Path) -> None:
    text = path.read_text(encoding="utf-8")
    for pat in (r"\+\+", r"\borelse\b", r"\bcatch\s*\|", r"::", r"\bgen\b"):
        if re.search(pat, text):
            raise AssertionError(f"Forbidden legacy token {pat} in {path}")


def main() -> int:
    verify_kova_hygiene(KOVA_PATH)
    data = json.loads(FIXTURE_PATH.read_text(encoding="utf-8"))
    names = {p["plan_name"] for p in data["canonical_plans"]}
    required = {"ssg_article", "ssr_private_account", "web_spa_workbench", "ssg_shell_plus_ssr_boundary"}
    assert required.issubset(names), f"Missing canonical plans: {required - names}"

    for plan in data["canonical_plans"]:
        ok, code = validate_plan(plan)
        if not ok:
            raise AssertionError(f"Canonical plan {plan['plan_name']} failed with {code}")

    for neg in data["negative_plans"]:
        ok, code = validate_plan(neg["plan"])
        if ok or code != neg["expected_code"]:
            raise AssertionError(f"Negative case {neg['case_id']} got ({ok}, {code}), expected {neg['expected_code']}")

    print(f"OK: verified {len(data['canonical_plans'])} canonical RoutePlans and {len(data['negative_plans'])} negative cases.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

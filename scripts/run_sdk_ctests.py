"""Run the full suite and require a passing result for each SDK CTest."""

import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path


# Keep this list independent of CMake registration so missing tests fail CI.
SDK_TESTS = {
    "kova_supervisor_tests",
    "kova_handoff_tests",
    "kova_handoff_rejections",
    "kova_app_scopes_tests",
    "kova_hybrid_sdk_tests",
    "kova_hybrid_component_tests",
    "kova_pure_cdp_dev_host_tests",
    "kova_pure_scene_core_tests",
    "kova_pure_tooling_cli_tests",
    "kova_pure_tui_workbench_tests",
    "kova_pure_view_backend_tests",
    "kova_showcase_app",
    "kova_stage1_state_snap",
    "kova_stage1_ui_behaviors_base",
    "kova_stage1_ui_motion_spring",
    "kova_stage1_ui_rx_selector",
    "kova_stage1_ui_text_input_client",
    "kova_stage1_ui_views",
    "kova_ui_canvas",
    "kova_ui_clock_controller_tests",
    "kova_ui_fmt_lint_tests",
    "kova_ui_gpu_view",
    "kova_ui_hatch_check",
    "kova_ui_reactive_10k_bench",
    "kova_ui_workbench",
    "kova_ui_workbench_table",
}


def main() -> int:
    require_kview = "--require-kview" in sys.argv
    args = [arg for arg in sys.argv[1:] if arg != "--require-kview"]
    required = set(SDK_TESTS)
    if require_kview:
        required.add("kova_kview_package_opt_in")
        required.add("kova_kview_runtime_link")
        required.add("kova_ed25519_sandbox_tests")
    with tempfile.TemporaryDirectory() as directory:
        report = Path(directory) / "ctest.xml"
        result = subprocess.run([
            "ctest", *args, "--no-tests=error",
            "--output-on-failure", "--output-junit", str(report),
        ], check=False)
        if not report.is_file():
            print("CTest produced no JUnit report", file=sys.stderr)
            return 1
        cases = {case.attrib["name"]: case for case in ET.parse(report).iter("testcase")}

    missing = required - cases.keys()
    unsuccessful = {
        name for name in required & cases.keys()
        if cases[name].get("status") != "run"
        or any(cases[name].find(tag) is not None for tag in ("skipped", "failure", "error"))
    }
    if missing:
        print("Missing SDK CTests: " + ", ".join(sorted(missing)), file=sys.stderr)
    if unsuccessful:
        print("SDK CTests without a passing run: " + ", ".join(sorted(unsuccessful)), file=sys.stderr)
    if not missing and not unsuccessful:
        print(f"All {len(required)} required SDK CTests ran and passed")
    return result.returncode or int(bool(missing or unsuccessful))


if __name__ == "__main__":
    sys.exit(main())

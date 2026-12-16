"""Executable runner for `@ui_test` cases with per-run isolation, parallel execution,
and guaranteed failure evidence preservation (`KOV-1733`).
"""

from __future__ import annotations

import concurrent.futures
import dataclasses
import pathlib
from typing import Any, Callable

from tools.ui_test.discovery import DiscoveredUiTest, discover_python_ui_tests
from tools.ui_test.harness import CaptureKind, UiTestContext


@dataclasses.dataclass
class UiTestRunResult:
    test_name: str
    run_id: str
    passed: bool
    output_dir: str
    report_md: str
    report_html: str
    manifest_path: str
    teardown: dict[str, Any]
    error_type: str = ""
    error_message: str = ""
    manifest: dict[str, Any] | None = None


def run_ui_test(
    test_fn: Callable[[UiTestContext], Any],
    *,
    test_name: str | None = None,
    output_root: str | pathlib.Path | None = None,
    source_revision: str = "HEAD",
    build_identity: str = "kova-ui-test-harness@v1",
    capture_kind: str = CaptureKind.SOFTWARE_REFERENCE,
    require_complete_frame: bool = True,
) -> UiTestRunResult:
    """Runs a single `@ui_test` function inside an isolated `UiTestContext`, preserving
    all collected evidence on failure and draining all tasks/subscriptions on teardown.
    """
    meta = getattr(test_fn, "__ui_test_meta__", None)
    resolved_name = test_name or (meta["name"] if isinstance(meta, dict) else test_fn.__name__)
    ctx = UiTestContext(
        resolved_name,
        output_root=output_root,
        source_revision=source_revision,
        build_identity=build_identity,
        capture_kind=capture_kind,
        require_complete_frame=require_complete_frame,
    )
    passed = False
    err_type = ""
    err_code = ""
    err_msg = ""
    try:
        test_fn(ctx)
        passed = True
    except Exception as exc:
        passed = False
        err_type = type(exc).__name__
        err_code = getattr(exc, "code", err_type.upper())
        err_msg = str(exc)
    finally:
        # Finalize report BEFORE closing target so semantic tree & evidence remain intact
        manifest = ctx.report.finalize(
            passed=passed,
            failure_stage="" if passed else "test_execution",
            failure_code="" if passed else err_code,
            failure_message="" if passed else err_msg,
        )
        teardown = ctx.close()

    return UiTestRunResult(
        test_name=resolved_name,
        run_id=ctx.run_id,
        passed=passed,
        output_dir=str(ctx.output_dir),
        report_md=str(ctx.output_dir / "report.md"),
        report_html=str(ctx.output_dir / "report.html"),
        manifest_path=str(ctx.output_dir / "evidence-manifest.json"),
        teardown=teardown,
        error_type=err_type,
        error_message=err_msg,
        manifest=manifest,
    )


def run_discovered_suite(
    namespace_or_module: Any,
    *,
    output_root: str | pathlib.Path,
    max_workers: int = 1,
) -> list[UiTestRunResult]:
    """Discovers and runs all `@ui_test` functions in `namespace_or_module` with isolated workspaces."""
    tests: list[DiscoveredUiTest] = discover_python_ui_tests(namespace_or_module)
    runnable = [t for t in tests if t.fn is not None]
    if max_workers <= 1 or len(runnable) <= 1:
        return [run_ui_test(t.fn, test_name=t.name, output_root=output_root) for t in runnable if t.fn is not None]

    results: list[UiTestRunResult] = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
        futs = [
            pool.submit(run_ui_test, t.fn, test_name=t.name, output_root=output_root)
            for t in runnable
            if t.fn is not None
        ]
        for fut in futs:
            results.append(fut.result())
    return results

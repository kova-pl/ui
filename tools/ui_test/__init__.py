"""KOV-1733: `@ui_test` component interaction, unified dataflow & executable report harness."""

from tools.ui_test.discovery import (
    DiscoveredUiTest,
    discover_kova_ui_tests,
    discover_python_ui_tests,
    ui_test,
    verify_mod_kova_uitest_wiring,
)
from tools.ui_test.harness import (
    CaptureHonestyError,
    CaptureKind,
    FrameBarrierReceipt,
    LocatorError,
    NativeIslandHole,
    SemanticLocator,
    SemanticNode,
    UiScopeManager,
    UiTestClock,
    UiTestContext,
    ViewportSpec,
)
from tools.ui_test.report import (
    Mp4RecordingResult,
    UiTestReport,
    verify_mp4_with_ffprobe,
)

__all__ = [
    "CaptureHonestyError",
    "CaptureKind",
    "DiscoveredUiTest",
    "FrameBarrierReceipt",
    "LocatorError",
    "Mp4RecordingResult",
    "NativeIslandHole",
    "SemanticLocator",
    "SemanticNode",
    "UiScopeManager",
    "UiTestClock",
    "UiTestContext",
    "UiTestReport",
    "ViewportSpec",
    "discover_kova_ui_tests",
    "discover_python_ui_tests",
    "ui_test",
    "verify_mod_kova_uitest_wiring",
    "verify_mp4_with_ffprobe",
]

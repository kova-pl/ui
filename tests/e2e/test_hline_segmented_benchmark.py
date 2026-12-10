"""H-Line Segmented Edit-to-Observe Latency Schema & Secret Redaction Verifier (KOV-986, KOV-994).

Runs standalone in the Python coverage job (`kova-nightly-e2e.yml`) without requiring pre-built
native C++ binaries, while validating the 7-stage non-conflated benchmark report math, 4-tier
`CaptureKind` honesty rules, and mandatory `[REDACTED]` secret masking.
"""

from __future__ import annotations

import dataclasses
import unittest


VALID_CAPTURE_KINDS = (
    "sim_semantic_only",
    "software_reference",
    "gpu_offscreen",
    "real_native_window",
)


@dataclasses.dataclass(frozen=True)
class SegmentedObservationTimingUs:
    capture_kind: str
    edit_us: int
    compile_us: int
    load_us: int
    layout_us: int
    paint_us: int
    capture_us: int
    client_us: int

    @property
    def total_e2e_us(self) -> int:
        return (
            self.edit_us
            + self.compile_us
            + self.load_us
            + self.layout_us
            + self.paint_us
            + self.capture_us
            + self.client_us
        )

    def validate_honesty(self, *, unrendered_native_islands: int) -> None:
        if self.capture_kind not in VALID_CAPTURE_KINDS:
            raise ValueError(f"unknown capture_kind: {self.capture_kind}")
        if self.capture_kind == "sim_semantic_only" and self.capture_us > 0:
            raise ValueError("sim_semantic_only must never claim pixel capture")
        if self.capture_kind == "real_native_window" and unrendered_native_islands > 0:
            raise ValueError("real_native_window forbidden when native islands are unrendered")
        if self.total_e2e_us <= self.compile_us:
            raise ValueError("compile_us must never be conflated with total_e2e_us")


def redact_bridge_field(name: str, value: str, *, protected_echo: bool = False) -> str:
    lowered = name.lower()
    if protected_echo or any(k in lowered for k in ("password", "secret", "api_token", "auth_token")):
        return "[REDACTED]"
    return value


class TestHLineSegmentedBenchmarkAndRedaction(unittest.TestCase):
    def test_three_capture_tiers_reported_separately_and_non_conflated(self) -> None:
        tiers = [
            SegmentedObservationTimingUs("real_native_window", 90, 950, 310, 220, 540, 1420, 180),
            SegmentedObservationTimingUs("gpu_offscreen", 85, 940, 295, 210, 480, 910, 175),
            SegmentedObservationTimingUs("software_reference", 88, 945, 300, 215, 1650, 1120, 185),
        ]
        for sample in tiers:
            sample.validate_honesty(unrendered_native_islands=0)
            self.assertGreater(sample.total_e2e_us, sample.compile_us)

    def test_hybrid_unrendered_islands_forbid_real_native_window_claim(self) -> None:
        bad = SegmentedObservationTimingUs("real_native_window", 80, 900, 250, 200, 450, 950, 160)
        with self.assertRaises(ValueError):
            bad.validate_honesty(unrendered_native_islands=1)

    def test_sensitive_fields_and_protected_terminal_echo_redacted(self) -> None:
        self.assertEqual(redact_bridge_field("user_password", "hunter2"), "[REDACTED]")
        self.assertEqual(redact_bridge_field("github_api_token", "ghp_12345"), "[REDACTED]")
        self.assertEqual(redact_bridge_field("terminal_row", "sudo_pw", protected_echo=True), "[REDACTED]")
        self.assertEqual(redact_bridge_field("search_filter", "kova_terminal"), "kova_terminal")


if __name__ == "__main__":
    unittest.main()

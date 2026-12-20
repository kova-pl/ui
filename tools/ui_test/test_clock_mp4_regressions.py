#!/usr/bin/env python3
"""Regression tests for deterministic UiTestClock callback cap enforcement and
fixed-framerate MP4 duration consistency.
"""

from __future__ import annotations

import pathlib
import sys
import tempfile
import unittest

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.ui_test.dbx_consumer import CounterListFixtureComponent
from tools.ui_test.harness import UiTestClock, UiTestContext, ViewportSpec
from tools.ui_test.report import verify_mp4_with_ffprobe


class TestClockAndMp4Regressions(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory(prefix="kova_clock_mp4_reg_")
        self.out_root = pathlib.Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    # ------------------------------------------------------------------
    # UiTestClock deterministic timer draining regressions
    # ------------------------------------------------------------------

    def test_clock_allows_exact_callback_cap_and_preserves_future_timers(self) -> None:
        clock = UiTestClock(start_ms=0)
        cap = clock.MAX_CALLBACKS_PER_DRIVE
        fired_due = 0
        fired_future = 0

        def _on_due() -> None:
            nonlocal fired_due
            fired_due += 1

        def _on_future() -> None:
            nonlocal fired_future
            fired_future += 1

        for _ in range(cap):
            clock.schedule(10, _on_due)
        clock.schedule(25, _on_future)

        now = clock.advance(10)
        self.assertEqual(now, 10)
        self.assertEqual(fired_due, cap)
        self.assertEqual(fired_future, 0)
        self.assertEqual(clock.pending_count(), 1)

        now = clock.advance(15)
        self.assertEqual(now, 25)
        self.assertEqual(fired_future, 1)
        self.assertTrue(clock.is_quiescent())

    def test_clock_advance_raises_when_due_timers_exceed_callback_cap(self) -> None:
        clock = UiTestClock(start_ms=0)
        cap = clock.MAX_CALLBACKS_PER_DRIVE
        fired = 0

        def _inc() -> None:
            nonlocal fired
            fired += 1

        for _ in range(cap + 1):
            clock.schedule(10, _inc)

        with self.assertRaises(RuntimeError) as ctx:
            clock.advance(10)

        self.assertIn("MAX_CALLBACKS_PER_DRIVE", str(ctx.exception))
        self.assertEqual(fired, cap)
        self.assertEqual(clock.pending_count(), 1)

        # Ensure _driving lock was cleanly released in finally so subsequent calls work
        clock.advance(0)
        self.assertEqual(fired, cap + 1)
        self.assertTrue(clock.is_quiescent())

    def test_clock_self_rescheduling_zero_delay_chain_raises_on_advance_and_settle(self) -> None:
        for mode in ("advance", "settle"):
            with self.subTest(mode=mode):
                clock = UiTestClock(start_ms=0)
                fired = 0

                def _loop() -> None:
                    nonlocal fired
                    fired += 1
                    clock.schedule(0, _loop)

                clock.schedule(0, _loop)

                with self.assertRaises(RuntimeError) as ctx:
                    if mode == "advance":
                        clock.advance(10)
                    else:
                        clock.settle(100)

                self.assertIn("MAX_CALLBACKS_PER_DRIVE", str(ctx.exception))
                self.assertEqual(fired, clock.MAX_CALLBACKS_PER_DRIVE)
                self.assertGreaterEqual(clock.pending_count(), 1)

    def test_clock_film_raises_when_step_exceeds_callback_cap(self) -> None:
        clock = UiTestClock(start_ms=0)
        cap = clock.MAX_CALLBACKS_PER_DRIVE

        for _ in range(cap + 5):
            clock.schedule(50, lambda: None)

        with self.assertRaises(RuntimeError) as ctx:
            clock.film(100, 100, lambda _elapsed, _now: None)

        self.assertIn("MAX_CALLBACKS_PER_DRIVE", str(ctx.exception))

    # ------------------------------------------------------------------
    # record_mp4 duration / step_ms consistency regressions
    # ------------------------------------------------------------------

    def _make_mounted_context(self, name: str) -> UiTestContext:
        ctx = UiTestContext(name, output_root=self.out_root)
        ctx.mount(
            CounterListFixtureComponent,
            props={"initial_count": 0},
            viewport=ViewportSpec(width=320, height=200),
        )
        return ctx

    def test_record_mp4_rejects_non_divisible_duration_250ms_step_100ms(self) -> None:
        ctx = self._make_mounted_context("mp4_non_divisible_250_100")
        try:
            clock_before = ctx.clock.now_ms()
            with self.assertRaises(ValueError) as err:
                ctx.report.record_mp4(
                    "invalid_250ms.mp4",
                    "Invalid 250ms recording with 100ms step",
                    duration_ms=250,
                    step_ms=100,
                )
            self.assertIn("250", str(err.exception))
            self.assertIn("100", str(err.exception))
            self.assertEqual(ctx.clock.now_ms(), clock_before)
            self.assertEqual(len(ctx.report.mp4_assets), 0)
            self.assertFalse((ctx.report.assets_dir / "invalid_250ms.mp4").exists())
        finally:
            ctx.close()

    def test_record_mp4_rejects_duration_shorter_than_step(self) -> None:
        ctx = self._make_mounted_context("mp4_short_50_100")
        try:
            with self.assertRaises(ValueError):
                ctx.report.record_mp4(
                    "invalid_50ms.mp4",
                    "Invalid 50ms recording with 100ms step",
                    duration_ms=50,
                    step_ms=100,
                )
            self.assertEqual(len(ctx.report.mp4_assets), 0)
        finally:
            ctx.close()

    def test_record_mp4_1000ms_100ms_preserves_10_frames_and_1s_duration(self) -> None:
        ctx = self._make_mounted_context("mp4_valid_1000_100")
        try:
            res = ctx.report.record_mp4(
                "valid_1000ms.mp4",
                "Valid 1000ms recording at 100ms step",
                duration_ms=1000,
                step_ms=100,
            )
            self.assertEqual(res.frame_count, 10)
            self.assertEqual(res.timestamps_ms, tuple(range(0, 1000, 100)))
            self.assertAlmostEqual(res.fps, 10.0, places=6)
            self.assertEqual(res.scripted_duration_ms, 1000)
            self.assertTrue(res.playable_verified)
            self.assertEqual(res.probed_nb_frames, 10)
            self.assertIsNotNone(res.probed_duration_sec)
            assert res.probed_duration_sec is not None
            self.assertAlmostEqual(res.probed_duration_sec, 1.0, delta=0.05)

            probe = verify_mp4_with_ffprobe(res.absolute_path)
            self.assertTrue(probe["valid"])
            self.assertEqual(probe["nb_frames"], 10)
            self.assertAlmostEqual(probe["duration_sec"], 1.0, delta=0.05)
        finally:
            ctx.close()

    def test_record_mp4_single_step_100ms_100ms_produces_1_frame_and_100ms_duration(self) -> None:
        ctx = self._make_mounted_context("mp4_valid_100_100")
        try:
            res = ctx.report.record_mp4(
                "valid_100ms.mp4",
                "Valid single-frame 100ms recording",
                duration_ms=100,
                step_ms=100,
            )
            self.assertEqual(res.frame_count, 1)
            self.assertEqual(res.timestamps_ms, (0,))
            self.assertAlmostEqual(res.fps, 10.0, places=6)
            self.assertTrue(res.playable_verified)
            self.assertEqual(res.probed_nb_frames, 1)
            self.assertIsNotNone(res.probed_duration_sec)
            assert res.probed_duration_sec is not None
            self.assertAlmostEqual(res.probed_duration_sec, 0.1, delta=0.05)
        finally:
            ctx.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)

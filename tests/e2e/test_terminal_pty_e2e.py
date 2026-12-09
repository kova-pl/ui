"""Real POSIX PTY + VT E2E tests and screenshot provenance verification.

These tests execute real child processes over OS pseudo-terminals (pty.openpty)
rather than mocks, and validate real rendered screenshot manifests when
KOVA_SCREENSHOT_MANIFEST is provided by the test runner or CI workflow.
"""

from __future__ import annotations

import errno
import fcntl
import json
import os
import pty
import re
import select
import struct
import subprocess
import termios
import time
import unittest
from pathlib import Path


ANSI_SGR_RE = re.compile(rb"\x1b\[([0-9;]*)m")


def _read_until_eof(master_fd: int, timeout_s: float = 5.0) -> bytes:
    chunks: list[bytes] = []
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        remaining = max(0.01, deadline - time.monotonic())
        ready, _, _ = select.select([master_fd], [], [], remaining)
        if not ready:
            continue
        try:
            data = os.read(master_fd, 4096)
        except OSError as exc:
            if exc.errno == errno.EIO:
                break
            raise
        if not data:
            break
        chunks.append(data)
    return b"".join(chunks)


def _set_pty_winsize(fd: int, rows: int, cols: int) -> None:
    winsize = struct.pack("HHHH", rows, cols, 0, 0)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, winsize)


class TestTerminalPtyE2E(unittest.TestCase):
    def test_real_pty_lossless_capture_and_ansi_sgr(self) -> None:
        master_fd, slave_fd = pty.openpty()
        try:
            _set_pty_winsize(slave_fd, 24, 80)
            proc = subprocess.Popen(
                [
                    "/bin/sh",
                    "-c",
                    r"printf '\033[32mKOVA_OK\033[0m \033[1;34mUTF8:你好\033[0m\n'",
                ],
                stdin=slave_fd,
                stdout=slave_fd,
                stderr=slave_fd,
                close_fds=True,
                start_new_session=True,
            )
            os.close(slave_fd)
            slave_fd = -1

            raw = _read_until_eof(master_fd)
            exit_code = proc.wait(timeout=5)
            self.assertEqual(exit_code, 0)
            self.assertIn(b"KOVA_OK", raw)
            self.assertIn("UTF8:你好".encode("utf-8"), raw)

            sgr_codes = [m.group(1).decode("ascii") for m in ANSI_SGR_RE.finditer(raw)]
            self.assertIn("32", sgr_codes)
            self.assertIn("1;34", sgr_codes)
            self.assertIn("0", sgr_codes)
        finally:
            if slave_fd >= 0:
                os.close(slave_fd)
            os.close(master_fd)

    def test_real_pty_window_resize_tiocswinsz_sigwinch(self) -> None:
        master_fd, slave_fd = pty.openpty()
        try:
            _set_pty_winsize(slave_fd, 24, 80)
            script = (
                "got_winch=0; "
                "trap 'got_winch=1' WINCH; "
                "printf 'READY\\n'; "
                "read dummy; "
                "sz=$(stty size); "
                "printf 'SIZE:%s WINCH:%s\\n' \"$sz\" \"$got_winch\""
            )
            def _attach_ctty() -> None:
                os.setsid()
                fcntl.ioctl(0, termios.TIOCSCTTY, 0)

            proc = subprocess.Popen(
                ["/bin/sh", "-c", script],
                stdin=slave_fd,
                stdout=slave_fd,
                stderr=slave_fd,
                close_fds=True,
                preexec_fn=_attach_ctty,
            )
            os.close(slave_fd)
            slave_fd = -1

            buf = b""
            deadline = time.monotonic() + 5.0
            while b"READY" not in buf and time.monotonic() < deadline:
                ready, _, _ = select.select([master_fd], [], [], 0.2)
                if ready:
                    buf += os.read(master_fd, 4096)
            self.assertIn(b"READY", buf)

            # Resize the PTY to 42 rows x 132 cols and unblock child read
            _set_pty_winsize(master_fd, 42, 132)
            time.sleep(0.05)
            os.write(master_fd, b"go\n")

            tail = _read_until_eof(master_fd)
            exit_code = proc.wait(timeout=5)
            self.assertEqual(exit_code, 0)
            combined = buf + tail
            self.assertIn(b"SIZE:42 132", combined)
            self.assertIn(b"WINCH:1", combined)
        finally:
            if slave_fd >= 0:
                os.close(slave_fd)
            os.close(master_fd)

    def test_real_pty_interactive_roundtrip_and_zero_zombies(self) -> None:
        master_fd, slave_fd = pty.openpty()
        try:
            proc = subprocess.Popen(
                ["/bin/sh", "-c", "read line && printf 'ECHO:%s\\n' \"$line\""],
                stdin=slave_fd,
                stdout=slave_fd,
                stderr=slave_fd,
                close_fds=True,
                start_new_session=True,
            )
            os.close(slave_fd)
            slave_fd = -1

            os.write(master_fd, b"kova-terminal-e2e\n")
            output = _read_until_eof(master_fd)
            exit_code = proc.wait(timeout=5)
            self.assertEqual(exit_code, 0)
            self.assertIn(b"ECHO:kova-terminal-e2e", output)

            # Confirm child is completely reaped (no zombie process left behind)
            with self.assertRaises(ChildProcessError):
                os.waitpid(proc.pid, os.WNOHANG)
        finally:
            if slave_fd >= 0:
                os.close(slave_fd)
            os.close(master_fd)


class TestScreenshotManifestProvenance(unittest.TestCase):
    def test_screenshot_manifest_provenance_contract(self) -> None:
        manifest_env = os.environ.get("KOVA_SCREENSHOT_MANIFEST")
        if not manifest_env:
            self.skipTest("KOVA_SCREENSHOT_MANIFEST not set (validated after native screenshot binary runs)")

        manifest_path = Path(manifest_env)
        self.assertTrue(manifest_path.is_file(), f"Missing manifest: {manifest_path}")
        data = json.loads(manifest_path.read_text(encoding="utf-8"))

        self.assertEqual(data["schema_version"], 1)
        self.assertEqual(data["capture_kind"], "SoftwareReference")
        self.assertNotEqual(data["capture_kind"], "RealNativeWindow")

        screenshots = data["screenshots"]
        self.assertGreaterEqual(len(screenshots), 4)
        out_dir = manifest_path.parent
        for item in screenshots:
            self.assertEqual(item["capture_kind"], "SoftwareReference")
            self.assertTrue(item["golden_probes_passed"])
            self.assertEqual(item["png_webp_rmse"], 0.0)
            png_path = out_dir / item["png_file"]
            webp_path = out_dir / item["webp_file"]
            self.assertTrue(png_path.is_file(), f"Missing PNG: {png_path}")
            self.assertTrue(webp_path.is_file(), f"Missing WebP: {webp_path}")
            self.assertEqual(png_path.read_bytes()[:8], b"\x89PNG\r\n\x1a\n")
            self.assertEqual(webp_path.read_bytes()[:4], b"RIFF")
            self.assertEqual(webp_path.read_bytes()[8:16], b"WEBPVP8L")


if __name__ == "__main__":
    unittest.main()

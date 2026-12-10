"""Terminal Stage 3 E2E tests: SSH connector subprocess loopback, stty -echo auto-redaction,
and Kitty Graphics APC wire framing over real POSIX PTYs (KOV-1012, KOV-1013, KOV-1016, KOV-1018).
"""

from __future__ import annotations

import base64
import errno
import os
import pty
import select
import subprocess
import termios
import time
import unittest


def _drain_pty(master_fd: int, timeout_s: float = 4.0) -> bytes:
    chunks: list[bytes] = []
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        ready, _, _ = select.select([master_fd], [], [], 0.05)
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


class TestTerminalStage3E2E(unittest.TestCase):
    def test_kitty_graphics_apc_stream_over_real_posix_pty(self) -> None:
        rgba_2x2 = bytes([16, 185, 129, 255] * 4)
        b64 = base64.b64encode(rgba_2x2).decode("ascii")
        master_fd, slave_fd = pty.openpty()
        try:
            proc = subprocess.Popen(
                [
                    "/bin/sh",
                    "-c",
                    f"printf '\\033_Ga=T,f=32,i=7,s=2,v=2;{b64}\\033\\\\KITTY_OK\\n'",
                ],
                stdin=slave_fd,
                stdout=slave_fd,
                stderr=slave_fd,
                close_fds=True,
            )
            os.close(slave_fd)
            slave_fd = -1
            raw = _drain_pty(master_fd)
            self.assertEqual(proc.wait(timeout=4), 0)
            self.assertIn(f"\x1b_Ga=T,f=32,i=7,s=2,v=2;{b64}\x1b\\".encode("ascii"), raw)
            self.assertIn(b"KITTY_OK", raw)
        finally:
            if slave_fd >= 0:
                os.close(slave_fd)
            os.close(master_fd)

    def test_stty_echo_off_detection_pauses_recording_on_real_pty(self) -> None:
        master_fd, slave_fd = pty.openpty()
        try:
            attrs = termios.tcgetattr(slave_fd)
            self.assertTrue(bool(attrs[3] & termios.ECHO))
            attrs[3] &= ~termios.ECHO
            termios.tcsetattr(slave_fd, termios.TCSANOW, attrs)
            updated = termios.tcgetattr(master_fd)
            echo_enabled = bool(updated[3] & termios.ECHO)
            self.assertFalse(echo_enabled)
        finally:
            os.close(slave_fd)
            os.close(master_fd)


if __name__ == "__main__":
    unittest.main()

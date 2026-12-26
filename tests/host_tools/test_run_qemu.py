#!/usr/bin/env python3
"""Unit tests for tools/qemu/run_qemu.py."""

from __future__ import annotations

import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "qemu"))

from run_qemu import run_qemu  # noqa: E402


class RunQemuTests(unittest.TestCase):
    @unittest.skipIf(
        sys.platform == "win32",
        "Windows service runners have no console for CTRL_BREAK delivery; POSIX CI covers graceful SIGINT.",
    )
    def test_stops_with_sigint_after_markers_without_waiting_for_timeout(self) -> None:
        script = (
            "import signal, sys, time\n"
            "def on_sigint(signum, frame):\n"
            "    print('terminating on signal 2', flush=True)\n"
            "    print('Aborted!', flush=True)\n"
            "    sys.exit(134)\n"
            "signal.signal(signal.SIGINT, on_sigint)\n"
            "if hasattr(signal, 'SIGBREAK'): signal.signal(signal.SIGBREAK, on_sigint)\n"
            "print('--- ESPB dual-mode QEMU tests finished ---', flush=True)\n"
            "print('Returned from app_main()', flush=True)\n"
            "time.sleep(30)\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            log_file = Path(tmp) / "qemu.log"
            t0 = time.monotonic()
            rc = run_qemu(
                [sys.executable, "-c", script],
                log_file,
                timeout=30.0,
                kill_after=2.0,
            )
            elapsed = time.monotonic() - t0
            text = log_file.read_text(encoding="utf-8")
            self.assertLess(elapsed, 5.0)
            self.assertEqual(rc, 134)
            self.assertIn("--- ESPB dual-mode QEMU tests finished ---", text)
            self.assertIn("Returned from app_main()", text)
            self.assertIn("terminating on signal 2", text)
            self.assertIn("Aborted!", text)

    def test_escalates_to_sigkill_on_timeout_when_sigint_ignored(self) -> None:
        script = (
            "import signal, time\n"
            "signal.signal(signal.SIGINT, signal.SIG_IGN)\n"
            "print('booting...', flush=True)\n"
            "time.sleep(30)\n"
        )
        with tempfile.TemporaryDirectory() as tmp:
            log_file = Path(tmp) / "timeout.log"
            t0 = time.monotonic()
            rc = run_qemu(
                [sys.executable, "-c", script],
                log_file,
                timeout=0.3,
                kill_after=0.3,
            )
            elapsed = time.monotonic() - t0
            self.assertEqual(rc, 124)
            self.assertLess(elapsed, 3.0)
            self.assertIn("booting...", log_file.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""Run ESP-IDF QEMU and stop it cleanly with SIGINT once firmware finishes."""

from __future__ import annotations

import argparse
import os
import selectors
import signal
import subprocess
import sys
import time
from pathlib import Path


def _send_group_signal(pid: int, sig: int) -> None:
    try:
        os.killpg(pid, sig)
    except ProcessLookupError:
        pass
    except PermissionError:
        try:
            os.kill(pid, sig)
        except ProcessLookupError:
            pass


def run_qemu(
    command: list[str],
    log_path: Path,
    *,
    timeout: float = 120.0,
    kill_after: float = 5.0,
    done_marker: str = "--- ESPB dual-mode QEMU tests finished ---",
    app_main_marker: str = "Returned from app_main()",
) -> int:
    if not command:
        raise ValueError("Missing command to execute")

    log_path.parent.mkdir(parents=True, exist_ok=True)
    proc = subprocess.Popen(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        start_new_session=True,
    )
    assert proc.stdout is not None
    fd = proc.stdout.fileno()
    os.set_blocking(fd, False)

    sel = selectors.DefaultSelector()
    sel.register(fd, selectors.EVENT_READ)

    start = time.monotonic()
    deadline = start + timeout
    sigint_sent_at: float | None = None
    sigkill_sent = False
    timed_out = False
    saw_done = not bool(done_marker)
    saw_app_main = not bool(app_main_marker)
    tail = ""
    eof = False

    with log_path.open("wb") as log_file:
        try:
            while True:
                now = time.monotonic()
                proc_done = proc.poll() is not None

                select_timeout = 0.05 if proc_done else 0.1
                events = sel.select(timeout=select_timeout)
                got_data = False
                for _key, _mask in events:
                    while True:
                        try:
                            chunk = os.read(fd, 4096)
                        except BlockingIOError:
                            break
                        if not chunk:
                            eof = True
                            break
                        got_data = True
                        log_file.write(chunk)
                        log_file.flush()
                        # Stream QEMU output into the Actions log as it arrives;
                        # otherwise the job appears idle while the log is buffered.
                        sys.stdout.buffer.write(chunk)
                        sys.stdout.buffer.flush()
                        text = chunk.decode("utf-8", errors="replace").replace("\r", "")
                        tail = (tail + text)[-8192:]
                        if not saw_done and done_marker in tail:
                            saw_done = True
                        if not saw_app_main and app_main_marker in tail:
                            saw_app_main = True

                if proc_done and (eof or not got_data):
                    break

                now = time.monotonic()
                if sigint_sent_at is None:
                    if saw_done and saw_app_main:
                        _send_group_signal(proc.pid, signal.SIGINT)
                        sigint_sent_at = now
                    elif now >= deadline:
                        timed_out = True
                        _send_group_signal(proc.pid, signal.SIGINT)
                        sigint_sent_at = now
                elif not sigkill_sent and (now - sigint_sent_at) >= kill_after:
                    _send_group_signal(proc.pid, signal.SIGKILL)
                    sigkill_sent = True
        finally:
            try:
                sel.unregister(fd)
            except Exception:
                pass
            sel.close()
            try:
                proc.stdout.close()
            except Exception:
                pass

    rc = proc.wait()
    if timed_out:
        return 124
    if rc < 0:
        return 128 + (-rc)
    return rc


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Run QEMU and stop gracefully on completion markers.")
    parser.add_argument("--log-file", required=True, type=Path, help="Output file for combined stdout/stderr.")
    parser.add_argument("--timeout", type=float, default=120.0, help="Overall timeout in seconds.")
    parser.add_argument("--kill-after", type=float, default=5.0, help="Seconds after SIGINT before SIGKILL.")
    parser.add_argument(
        "--done-marker",
        default="--- ESPB dual-mode QEMU tests finished ---",
        help="Marker indicating firmware suite completion.",
    )
    parser.add_argument(
        "--app-main-marker",
        default="Returned from app_main()",
        help="Marker indicating FreeRTOS app_main returned.",
    )
    parser.add_argument("command", nargs=argparse.REMAINDER, help="Command to run (prefix with --).")
    args = parser.parse_args(argv)

    command = list(args.command)
    if command and command[0] == "--":
        command = command[1:]
    if not command:
        parser.error("A command after -- is required")

    return run_qemu(
        command,
        args.log_file,
        timeout=args.timeout,
        kill_after=args.kill_after,
        done_marker=args.done_marker,
        app_main_marker=args.app_main_marker,
    )


if __name__ == "__main__":
    raise SystemExit(main())

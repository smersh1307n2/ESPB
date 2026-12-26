#!/usr/bin/env python3
"""Run ESP-IDF QEMU and stop it cleanly with SIGINT once firmware finishes."""

from __future__ import annotations

import argparse
import os
import queue
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path

_FORCE_KILL_SIGNAL = getattr(signal, "SIGKILL", 9)


def _send_group_signal(proc: subprocess.Popen[bytes], sig: int) -> None:
    if os.name == "nt":
        try:
            if sig == signal.SIGINT:
                # CTRL_BREAK is delivered to the new process group and maps to
                # SIGBREAK in Python children; CTRL_C is ignored for some groups.
                proc.send_signal(signal.CTRL_BREAK_EVENT)
            elif sig == _FORCE_KILL_SIGNAL:
                proc.kill()
            else:
                proc.send_signal(sig)
        except (ProcessLookupError, PermissionError, OSError, ValueError):
            pass
        return

    try:
        os.killpg(proc.pid, sig)
    except ProcessLookupError:
        pass
    except PermissionError:
        try:
            proc.send_signal(sig)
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
    popen_options: dict[str, object] = {}
    if os.name == "nt":
        popen_options["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP
    else:
        popen_options["start_new_session"] = True

    proc = subprocess.Popen(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        **popen_options,
    )
    assert proc.stdout is not None

    # A reader thread works for anonymous pipes on both Windows and POSIX.
    # selectors/os.set_blocking do not support Windows subprocess pipes.
    output_queue: queue.Queue[bytes | object] = queue.Queue()
    eof_marker = object()

    def read_output() -> None:
        try:
            while True:
                chunk = proc.stdout.read1(4096)
                if not chunk:
                    break
                output_queue.put(chunk)
        finally:
            output_queue.put(eof_marker)

    reader = threading.Thread(target=read_output, name="qemu-output-reader", daemon=True)
    reader.start()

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

                try:
                    item = output_queue.get(timeout=0.1)
                except queue.Empty:
                    item = None

                if item is eof_marker:
                    eof = True
                elif isinstance(item, bytes):
                    chunk = item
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

                if proc_done and eof:
                    break

                now = time.monotonic()
                if sigint_sent_at is None:
                    if saw_done and saw_app_main:
                        _send_group_signal(proc, signal.SIGINT)
                        sigint_sent_at = now
                    elif now >= deadline:
                        timed_out = True
                        _send_group_signal(proc, signal.SIGINT)
                        sigint_sent_at = now
                elif not sigkill_sent and (now - sigint_sent_at) >= kill_after:
                    _send_group_signal(proc, _FORCE_KILL_SIGNAL)
                    sigkill_sent = True
        finally:
            reader.join(timeout=2.0)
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

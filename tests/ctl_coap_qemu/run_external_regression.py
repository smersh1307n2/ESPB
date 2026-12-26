#!/usr/bin/env python3
"""Upload and execute the complete ESPB regression corpus over CoAP/Manager.

The firmware contains only the ESPB runtime, Manager and CoAP transport.
Every .espb payload is read from the host filesystem and sent through
UPLOAD_BEGIN/CHUNK/COMMIT, then registered and started through Manager.
"""
from __future__ import annotations

import argparse
import os
import re
import sys
import time
from pathlib import Path

from coap_ctl_client import (
    CoapCtlClient,
    EXEC_INTERP,
    EXEC_JIT,
    FLAG_ENABLED,
    ROLE_ONESHOT,
    SRC_MMAP_ZERO_COPY,
    crc32_le,
    pack_manifest_entry,
)

MODULE_ID_BASE = 0x45535000
EXPECTED_CORE_MODULES = 26
EXPECTED_BENCH_MODULES = 20


def core_module_names(espb_root: Path) -> list[str]:
    cmake = (espb_root / "main" / "CMakeLists.txt").read_text(encoding="utf-8")
    match = re.search(r"set\(ESPB_MODULE_FILES(.*?)\)", cmake, re.S)
    if not match:
        raise RuntimeError("Cannot find ESPB_MODULE_FILES in main/CMakeLists.txt")
    names = re.findall(r'"([^"]+\.espb)"', match.group(1))
    if len(names) != EXPECTED_CORE_MODULES:
        raise RuntimeError(
            f"Expected {EXPECTED_CORE_MODULES} core modules from CMake, found {len(names)}"
        )
    return names


def collect_modules(espb_root: Path, include_bench: bool) -> list[tuple[str, Path, int]]:
    main_dir = espb_root / "main"
    result: list[tuple[str, Path, int]] = []

    for name in core_module_names(espb_root):
        path = main_dir / name
        if not path.is_file():
            raise FileNotFoundError(f"Missing CMake-listed module: {path}")
        mode = EXEC_JIT if ".jit.espb" in name else EXEC_INTERP
        result.append((name, path, mode))

    if include_bench:
        interp = sorted(main_dir.glob("bench_interp__*.espb"))
        jit = sorted(main_dir.glob("bench_jit__*.espb"))
        if len(interp) != 10 or len(jit) != 10:
            raise RuntimeError(
                "Expected 10 interpreter + 10 JIT microbenchmark modules; "
                f"found {len(interp)} + {len(jit)}"
            )
        jit_by_name = {p.name.replace("bench_jit__", ""): p for p in jit}
        for path in interp:
            suffix = path.name.replace("bench_interp__", "")
            peer = jit_by_name.get(suffix)
            if peer is None:
                raise RuntimeError(f"Missing JIT microbenchmark twin for {path.name}")
            result.append((path.name, path, EXEC_INTERP))
            result.append((peer.name, peer, EXEC_JIT))

    for _, path, _ in result:
        data = path.read_bytes()
        if len(data) < 4:
            raise RuntimeError(f"Module too small: {path}")
    return result


def verify_visible_modules(
    cli: CoapCtlClient,
    expected: dict[int, tuple[str, int, int]],
    expected_total: int,
) -> None:
    total, items = cli.list_modules()
    if total != expected_total:
        raise RuntimeError(f"Manager LIST total={total}, expected={expected_total}")
    for item in items:
        module_id = item["module_id"]
        if module_id not in expected:
            raise RuntimeError(f"Unexpected module in Manager LIST: {item}")
        name, size, crc = expected[module_id]
        if item["source_size"] != size or item["source_crc32"] != crc:
            raise RuntimeError(
                f"Stored module mismatch for {name}: "
                f"size={item['source_size']}/{size}, "
                f"crc={item['source_crc32']:#x}/{crc:#x}"
            )
        if (item["presence_flags"] & 0x03) != 0x03:
            raise RuntimeError(f"{name} is not present in both source store and manifest: {item}")


def upload_all(
    cli: CoapCtlClient,
    modules: list[tuple[str, Path, int]],
    expected: dict[int, tuple[str, int, int]],
    start_index: int,
) -> dict[int, tuple[str, int, int]]:
    for index in range(start_index, len(modules)):
        name, path, exec_policy = modules[index]
        module_id = MODULE_ID_BASE + index
        data = path.read_bytes()
        crc = crc32_le(data)
        print(
            f"[UPLOAD] {index + 1}/{len(modules)} id={module_id:#010x} "
            f"file={name} size={len(data)} crc32={crc:#010x}",
            flush=True,
        )
        try:
            actual_crc = cli.upload_module(module_id, 1, data)
        except TimeoutError:
            # A lost CoAP response may follow a successful flash commit.
            # The Manager manifest is authoritative if this ID is already visible.
            total, visible = cli.list_modules()
            stored = {item["module_id"]: item for item in visible}
            item = stored.get(module_id)
            if not item or item["source_size"] != len(data) or item["source_crc32"] != crc:
                raise
            actual_crc = crc
        if actual_crc != crc:
            raise RuntimeError(f"Upload CRC mismatch for {name}: {actual_crc:#x} != {crc:#x}")
        entry = pack_manifest_entry(
            module_id,
            1,
            crc,
            order=index,
            role=ROLE_ONESHOT,
            exec_policy=exec_policy,
            source_mode=SRC_MMAP_ZERO_COPY,
            flags=FLAG_ENABLED,
            entry_name="app_main",
        )
        try:
            cli.upsert(entry)
        except TimeoutError:
            total, visible = cli.list_modules()
            stored = {item["module_id"]: item for item in visible}
            item = stored.get(module_id)
            if not item or item["source_size"] != len(data) or item["source_crc32"] != crc:
                cli.upsert(entry)
        expected[module_id] = (name, len(data), crc)
        time.sleep(0.05)

        # LIST responses are frame-size limited. Validate their total and every
        # visible record; execution below verifies all remaining IDs as well.
        if (index + 1) % 8 == 0 or index + 1 == len(modules):
            verify_visible_modules(cli, expected, index + 1)
            print(f"[VERIFY] committed={index + 1}/{len(modules)}", flush=True)

    return expected


def run_all(
    cli: CoapCtlClient,
    expected: dict[int, tuple[str, int, int]],
) -> None:
    for module_id, (name, _, _) in expected.items():
        print(f"[RUN] id={module_id:#010x} file={name}", flush=True)
        result = cli.start(module_id)
        status = cli.status()
        if status["active"] != 0:
            raise RuntimeError(
                f"ONESHOT module {name} left active slots behind: {status['active']}"
            )
        print(f"[DONE] file={name} result={result} active={status['active']}", flush=True)
        if "09_freertos_task" in name or "10_freertos_timer" in name:
            time.sleep(0.05)


def verify_dedup_token_isolation(cli: CoapCtlClient) -> None:
    # Reuse a CoAP MID from the same UDP endpoint with a fresh token. A cached
    # response for the previous token must not be replayed for this new exchange.
    mid = (cli._mid + 0x4000) & 0xFFFF
    cli._mid = mid
    cli.ping()
    cli._mid = mid
    cli.ping()
    cli._mid = (mid + 1) & 0xFFFF
    print("[COAP_DEDUP] same peer/MID with different tokens PASS", flush=True)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=5683)
    ap.add_argument("--path", default="ctl")
    ap.add_argument(
        "--espb-root",
        default=os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..")),
    )
    ap.add_argument("--skip-bench", action="store_true")
    ap.add_argument("--resume", action="store_true")
    ap.add_argument("--timeout", type=float, default=120.0)
    args = ap.parse_args()

    root = Path(args.espb_root).resolve()
    modules = collect_modules(root, not args.skip_bench)
    total_bytes = sum(path.stat().st_size for _, path, _ in modules)
    print(
        f"[PLAN] modules={len(modules)} bytes={total_bytes} "
        f"core={EXPECTED_CORE_MODULES} benchmarks={len(modules) - EXPECTED_CORE_MODULES}",
        flush=True,
    )

    cli = CoapCtlClient(args.host, args.port, args.path, timeout=30.0)
    version, session = cli.ping()
    verify_dedup_token_isolation(cli)
    caps = cli.caps()
    if caps["max_manifest_entries"] < len(modules):
        raise RuntimeError(
            f"Manager manifest capacity {caps['max_manifest_entries']} "
            f"< required {len(modules)}"
        )
    if caps["src_space"]["free_bytes"] < total_bytes + 8192:
        raise RuntimeError(
            f"Insufficient espb_src free space: {caps['src_space']['free_bytes']} "
            f"for {total_bytes} bytes + metadata reserve"
        )
    initial_total, initial_items = cli.list_modules()
    if initial_total > len(modules):
        raise RuntimeError(
            f"Manager already contains {initial_total} entries, more than corpus {len(modules)}"
        )
    expected: dict[int, tuple[str, int, int]] = {}
    if args.resume:
        if len(initial_items) != initial_total:
            raise RuntimeError(
                "Resume verification requires all paginated records to be visible "
                f"(total={initial_total}, visible={len(initial_items)})"
            )
        for index in range(initial_total):
            name, path, _ = modules[index]
            data = path.read_bytes()
            expected[MODULE_ID_BASE + index] = (name, len(data), crc32_le(data))
        verify_visible_modules(cli, expected, initial_total)
        start_index = initial_total
    else:
        if initial_total != 0 or initial_items:
            raise RuntimeError(
                "Dedicated test source partition is not empty. Use --resume only "
                f"for a verified partial run: total={initial_total}, items={initial_items}"
            )
        start_index = 0

    print(
        f"[READY] proto={version} session={session} "
        f"manifest={caps['max_manifest_entries']} "
        f"src_free={caps['src_space']['free_bytes']} "
        f"resume_at={start_index}",
        flush=True,
    )

    cli.sock.settimeout(30.0)
    expected = upload_all(cli, modules, expected, start_index)
    verify_visible_modules(cli, expected, len(expected))

    cli.timeout = args.timeout
    cli.sock.settimeout(args.timeout)
    print("[PERSIST] rebooting to verify all uploaded modules", flush=True)
    cli.reboot()
    time.sleep(0.8)
    cli.wait_for_ping(max_wait_s=35.0)
    verify_visible_modules(cli, expected, len(expected))
    print(f"[PERSIST] all {len(expected)} modules survived reboot", flush=True)

    run_all(cli, expected)

    print("[PERSIST] final reboot with all modules retained in Flash", flush=True)
    cli.reboot()
    time.sleep(0.8)
    cli.wait_for_ping(max_wait_s=35.0)
    verify_visible_modules(cli, expected, len(expected))
    final_status = cli.status()
    if final_status["active"] != 0:
        raise RuntimeError(f"Final active slot count is {final_status['active']}")
    print(
        f"EXTERNAL_REGRESSION=PASS uploaded={len(expected)}/{len(modules)} "
        f"executed={len(expected)}/{len(modules)} persisted={len(expected)}/{len(modules)} "
        f"final_manifest={len(expected)}",
        flush=True,
    )
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"EXTERNAL_REGRESSION=FAIL error={exc}", file=sys.stderr, flush=True)
        raise

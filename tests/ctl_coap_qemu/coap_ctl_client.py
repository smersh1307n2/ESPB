#!/usr/bin/env python3
"""RFC 7252 CoAP v1 UDP client & E2E verification suite for espb_ctl_coap."""

import argparse
import os
import socket
import struct
import sys
import time
import zlib

COAP_VER = 1
COAP_TYPE_CON = 0
COAP_TYPE_ACK = 2
COAP_CODE_POST = 0x02        # 0.02
COAP_CODE_CHANGED = 0x44     # 2.04
COAP_CODE_BAD_OPTION = 0x82  # 4.02
COAP_CODE_UNSUP_CF = 0x8F    # 4.15
COAP_OPT_URI_PATH = 11
COAP_OPT_CONTENT_FORMAT = 12
COAP_CF_OCTET_STREAM = 42

CTL_MAGIC = b"EC"
CTL_VER = 1
CTL_TYPE_REQ = 1
CTL_TYPE_RESP = 2

CMD_PING = 0x01
CMD_CAPS = 0x02
CMD_STATUS = 0x03
CMD_LIST = 0x04
CMD_UPLOAD_BEGIN = 0x10
CMD_UPLOAD_CHUNK = 0x11
CMD_UPLOAD_COMMIT = 0x12
CMD_UPLOAD_ABORT = 0x13
CMD_RAM_BEGIN = 0x20
CMD_RAM_CHUNK = 0x21
CMD_RAM_COMMIT_RUN = 0x22
CMD_RAM_ABORT = 0x23
CMD_UPSERT = 0x30
CMD_SET_FLAGS = 0x31
CMD_REMOVE = 0x32
CMD_START = 0x40
CMD_STOP = 0x41
CMD_STOP_ALL = 0x42
CMD_SWITCH = 0x43
CMD_ACTIVATE_SET = 0x44
CMD_RUN_SEQUENCE = 0x45
CMD_CALL_EXPORT = 0x46
CMD_REBOOT = 0x47

STATUS_OK = 0x00
STATUS_UNAUTHORIZED = 0x03

ROLE_ONESHOT = 0
ROLE_RESIDENT = 1

EXEC_AUTO = 0
EXEC_INTERP = 1
EXEC_JIT = 2
EXEC_AOT_XIP_ONLY = 3
EXEC_AOT_FORCE_RECOMPILE = 4

SRC_MMAP_ZERO_COPY = 0

FLAG_ENABLED = 1 << 0
FLAG_AUTO_START = 1 << 1

PRESENCE_IN_SRC = 1 << 0
PRESENCE_IN_MANIFEST = 1 << 1
PRESENCE_IS_ACTIVE = 1 << 2
PRESENCE_HAS_AOT = 1 << 4

SLOT_KIND_AOT = 2

REMOVE_AOT_CACHE = 1 << 0
REMOVE_CASCADE = 1 << 1

TRANS_PERSIST = 1 << 0
TRANS_ROLLBACK = 1 << 1
TRANS_CASCADE = 1 << 2
TRANS_STOP_OTHERS = 1 << 3

ARG_I32 = 1
ARG_U32 = 3


def crc32_le(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def encode_ctl_frame(seq: int, cmd: int, payload: bytes = b"", flags: int = 0) -> bytes:
    hdr = struct.pack("<2sBBHBBH", CTL_MAGIC, CTL_VER, CTL_TYPE_REQ, seq, cmd, flags, len(payload))
    body = hdr + payload
    return body + struct.pack("<I", crc32_le(body))


def decode_ctl_response(frame: bytes):
    if len(frame) < 15:
        raise ValueError(f"Short CTL response: {len(frame)} bytes")
    magic, ver, ftype, seq, cmd, flags, plen = struct.unpack_from("<2sBBHBBH", frame, 0)
    if magic != CTL_MAGIC or ver != CTL_VER or ftype != CTL_TYPE_RESP:
        raise ValueError(f"Invalid CTL header: {magic!r} v{ver} t{ftype}")
    if len(frame) != 14 + plen:
        raise ValueError(f"Length mismatch: got {len(frame)}, expected {14 + plen}")
    expected_crc = struct.unpack_from("<I", frame, 10 + plen)[0]
    actual_crc = crc32_le(frame[:10 + plen])
    if expected_crc != actual_crc:
        raise ValueError(f"CRC mismatch: {actual_crc:#x} != {expected_crc:#x}")
    payload = frame[10:10 + plen]
    status = payload[0]
    return seq, cmd, status, payload[1:]


def _encode_coap_opt_hdr(delta: int, length: int) -> bytes:
    ext = bytearray()
    if delta < 13:
        d_nib = delta
    elif delta < 269:
        d_nib = 13
        ext.append(delta - 13)
    else:
        d_nib = 14
        ext += struct.pack("!H", delta - 269)
    if length < 13:
        l_nib = length
    elif length < 269:
        l_nib = 13
        ext.append(length - 13)
    else:
        l_nib = 14
        ext += struct.pack("!H", length - 269)
    return bytes([(d_nib << 4) | l_nib]) + bytes(ext)


def encode_coap_post(
    mid: int,
    token: bytes,
    uri_path: str,
    payload: bytes,
    content_format: int | None = COAP_CF_OCTET_STREAM,
    extra_options: list[tuple[int, bytes]] | None = None,
) -> bytes:
    first = (COAP_VER << 6) | (COAP_TYPE_CON << 4) | (len(token) & 0x0F)
    out = bytearray(struct.pack("!BBH", first, COAP_CODE_POST, mid))
    out += token

    opts: list[tuple[int, bytes]] = []
    for seg in uri_path.strip("/").split("/"):
        if seg:
            opts.append((COAP_OPT_URI_PATH, seg.encode("utf-8")))
    if content_format is not None:
        if content_format == 0:
            cf_val = b""
        elif content_format <= 0xFF:
            cf_val = bytes([content_format])
        else:
            cf_val = struct.pack("!H", content_format)
        opts.append((COAP_OPT_CONTENT_FORMAT, cf_val))
    if extra_options:
        opts.extend(extra_options)
    opts.sort(key=lambda item: item[0])

    prev_opt = 0
    for opt_num, val in opts:
        delta = opt_num - prev_opt
        prev_opt = opt_num
        out += _encode_coap_opt_hdr(delta, len(val))
        out += val

    if payload:
        out.append(0xFF)
        out += payload
    return bytes(out)


def decode_coap_response(pkt: bytes):
    if len(pkt) < 4:
        raise ValueError("Short CoAP packet")
    b0, code, mid = struct.unpack_from("!BBH", pkt, 0)
    ver = (b0 >> 6) & 0x03
    tkl = b0 & 0x0F
    if ver != COAP_VER or len(pkt) < 4 + tkl:
        raise ValueError("Invalid CoAP header")
    token = pkt[4:4 + tkl]
    pos = 4 + tkl
    while pos < len(pkt):
        b = pkt[pos]
        if b == 0xFF:
            return code, mid, token, pkt[pos + 1:]
        pos += 1
        d = (b >> 4) & 0x0F
        l = b & 0x0F
        if d == 13:
            pos += 1
        elif d == 14:
            pos += 2
        if l == 13:
            l = 13 + pkt[pos]
            pos += 1
        elif l == 14:
            l = 269 + struct.unpack_from("!H", pkt, pos)[0]
            pos += 2
        pos += l
    return code, mid, token, b""


def encode_args(args: list[tuple[int, int]]) -> bytes:
    buf = bytearray([len(args)])
    for atype, raw_u64 in args:
        buf += struct.pack("<BQ", atype, raw_u64 & 0xFFFFFFFFFFFFFFFF)
    return bytes(buf)


def pack_manifest_entry(
    module_id: int,
    version: int,
    source_crc32: int,
    order: int,
    role: int,
    exec_policy: int,
    source_mode: int,
    flags: int,
    depends_on: list[int] | None = None,
    entry_name: str = "app_main",
    deinit_name: str = "",
    max_boot_attempts: int = 0,
) -> bytes:
    deps = list(depends_on or []) + [0, 0, 0, 0]
    deps = deps[:4]
    eb = entry_name.encode("utf-8")[:31].ljust(32, b"\x00")
    db = deinit_name.encode("utf-8")[:31].ljust(32, b"\x00")
    return struct.pack(
        "<IIIHBBBBBB4I32s32s",
        module_id,
        version,
        source_crc32,
        order,
        role,
        exec_policy,
        source_mode,
        flags,
        0,  # boot_attempts
        max_boot_attempts,
        deps[0], deps[1], deps[2], deps[3],
        eb,
        db,
    )


def parse_space(buf: bytes, offset: int) -> dict:
    vals = struct.unpack_from("<7I", buf, offset)
    return {
        "partition_size": vals[0],
        "pool_size": vals[1],
        "used_bytes": vals[2],
        "free_bytes": vals[3],
        "largest_free_block": vals[4],
        "largest_unmapped_block": vals[5],
        "active_map_count": vals[6],
    }


def parse_caps(pl: bytes) -> dict:
    assert len(pl) == 100, f"Expected CAPS len 100, got {len(pl)}"
    hdr = struct.unpack_from("<11I", pl, 0)
    return {
        "exec_caps": hdr[0],
        "src_caps": hdr[1],
        "feat_caps": hdr[2],
        "max_manifest_entries": hdr[3],
        "max_active_slots": hdr[4],
        "max_deps": hdr[5],
        "max_chunk_size": hdr[6],
        "max_ram_module_size": hdr[7],
        "aot_layout_hash": hdr[8],
        "active_count": hdr[9],
        "free_heap_bytes": hdr[10],
        "src_space": parse_space(pl, 44),
        "aot_space": parse_space(pl, 72),
    }


def parse_status(pl: bytes) -> dict:
    assert len(pl) == 72, f"Expected STATUS len 72, got {len(pl)}"
    active, free_heap, sess_state, _, _, sess_rx = struct.unpack_from("<IIBBHI", pl, 0)
    return {
        "active": active,
        "free_heap": free_heap,
        "session_state": sess_state,
        "session_received": sess_rx,
        "src_space": parse_space(pl, 16),
        "aot_space": parse_space(pl, 44),
    }


def parse_list(pl: bytes) -> tuple[int, list[dict]]:
    assert len(pl) >= 4, f"Short LIST payload: {len(pl)}"
    total, count = struct.unpack_from("<HH", pl, 0)
    items = []
    for i in range(count):
        off = 4 + i * 48
        fields = struct.unpack_from("<4IH6BBBHI4I", pl, off)
        items.append({
            "module_id": fields[0],
            "module_version": fields[1],
            "source_crc32": fields[2],
            "source_size": fields[3],
            "order": fields[4],
            "role": fields[5],
            "exec_policy": fields[6],
            "source_mode": fields[7],
            "flags": fields[8],
            "boot_attempts": fields[9],
            "max_boot_attempts": fields[10],
            "presence_flags": fields[11],
            "active_kind": fields[12],
            "active_refcount": fields[14],
            "depends_on": list(fields[15:19]),
        })
    return total, items


class CoapCtlClient:
    def __init__(self, host: str, port: int = 5683, uri_path: str = "ctl", timeout: float = 4.0):
        self.addr = (host, port)
        self.uri_path = uri_path
        self.timeout = timeout
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.settimeout(timeout)
        self._seq = 1
        self._mid = 1

    def send_raw_coap(
        self,
        cmd: int,
        payload: bytes = b"",
        content_format: int | None = COAP_CF_OCTET_STREAM,
        extra_options: list[tuple[int, bytes]] | None = None,
        retries: int = 3,
    ):
        seq = self._seq
        self._seq = (self._seq + 1) & 0xFFFF
        mid = self._mid
        self._mid = (self._mid + 1) & 0xFFFF
        token = os.urandom(4)
        frame = encode_ctl_frame(seq, cmd, payload)
        pkt = encode_coap_post(mid, token, self.uri_path, frame, content_format, extra_options)
        timeout = self.timeout
        for attempt in range(retries):
            self.sock.sendto(pkt, self.addr)
            deadline = time.monotonic() + timeout
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                self.sock.settimeout(remaining)
                try:
                    data, _ = self.sock.recvfrom(2048)
                except (socket.timeout, TimeoutError):
                    break
                try:
                    code, rmid, rtok, rpl = decode_coap_response(data)
                except (ValueError, struct.error, IndexError):
                    continue
                # A previous retransmission or another concurrent request may
                # leave an unrelated response queued on this UDP socket. Ignore
                # it and keep waiting for this request's MID + token.
                if rmid == mid and rtok == token:
                    self.sock.settimeout(timeout)
                    return code, rpl
        self.sock.settimeout(timeout)
        raise TimeoutError("No CoAP response")

    def send_cmd(self, cmd: int, payload: bytes = b"", retries: int = 3):
        code, rpl = self.send_raw_coap(cmd, payload, retries=retries)
        if code != COAP_CODE_CHANGED:
            raise RuntimeError(f"CoAP error code: {code:#x}")
        return decode_ctl_response(rpl)

    def send_expect_ok(self, cmd: int, payload: bytes = b"") -> bytes:
        _, _, st, pl = self.send_cmd(cmd, payload)
        assert st == STATUS_OK, f"CMD {cmd:#x} failed with status={st:#x}"
        return pl

    def ping(self) -> tuple[int, int]:
        pl = self.send_expect_ok(CMD_PING)
        return pl[0], pl[1]

    def caps(self) -> dict:
        return parse_caps(self.send_expect_ok(CMD_CAPS))

    def status(self) -> dict:
        return parse_status(self.send_expect_ok(CMD_STATUS))

    def list_modules(self) -> tuple[int, list[dict]]:
        # LIST is frame-size limited. Fetch all records with the protocol's
        # [start_idx:u16][max_items:u16] pagination fields.
        page_size = 16
        start = 0
        all_items: list[dict] = []
        total: int | None = None
        while total is None or start < total:
            payload = struct.pack("<HH", start, page_size)
            page_total, items = parse_list(self.send_expect_ok(CMD_LIST, payload))
            if total is None:
                total = page_total
            elif page_total != total:
                raise RuntimeError(
                    f"Manager LIST total changed during pagination: {page_total} != {total}"
                )
            if not items and start < total:
                raise RuntimeError(
                    f"Manager LIST pagination stalled at {start}/{total}"
                )
            all_items.extend(items)
            start += len(items)
        return (total or 0), all_items

    def upload_module(self, module_id: int, version: int, data: bytes, flags: int = 0) -> int:
        pl = self.send_expect_ok(
            CMD_UPLOAD_BEGIN,
            struct.pack("<IIII", module_id, version, len(data), flags),
        )
        max_chunk = struct.unpack_from("<I", pl, 0)[0]
        step = min(max_chunk, 768)
        assert step >= 32, f"Unexpected tiny server chunk {max_chunk}"
        off = 0
        while off < len(data):
            chunk = data[off:off + step]
            rpl = self.send_expect_ok(CMD_UPLOAD_CHUNK, struct.pack("<I", off) + chunk)
            rx_total = struct.unpack_from("<I", rpl, 0)[0]
            off += len(chunk)
            assert rx_total == off, f"Upload rx mismatch: {rx_total} != {off}"
        expected_crc = crc32_le(data)
        cpl = self.send_expect_ok(CMD_UPLOAD_COMMIT, struct.pack("<I", expected_crc))
        actual_crc = struct.unpack_from("<I", cpl, 0)[0]
        assert actual_crc == expected_crc
        return actual_crc

    def ram_run(
        self,
        module_id: int,
        version: int,
        data: bytes,
        role: int = ROLE_ONESHOT,
        exec_policy: int = EXEC_AUTO,
        entry_name: str = "app_main",
        args: list[tuple[int, int]] | None = None,
    ) -> int:
        eb = entry_name.encode("utf-8")[:31].ljust(32, b"\x00")
        db = b"\x00" * 32
        begin_pl = struct.pack(
            "<IIIBBH4I32s32s",
            module_id, version, len(data), role, exec_policy, 0,
            0, 0, 0, 0, eb, db,
        )
        pl = self.send_expect_ok(CMD_RAM_BEGIN, begin_pl)
        max_chunk = struct.unpack_from("<I", pl, 0)[0]
        step = min(max_chunk, 768)
        off = 0
        while off < len(data):
            chunk = data[off:off + step]
            self.send_expect_ok(CMD_RAM_CHUNK, struct.pack("<I", off) + chunk)
            off += len(chunk)
        commit_pl = struct.pack("<I", crc32_le(data)) + encode_args(args or [])
        rpl = self.send_expect_ok(CMD_RAM_COMMIT_RUN, commit_pl)
        return struct.unpack_from("<q", rpl, 0)[0]

    def upsert(self, entry_bytes: bytes):
        self.send_expect_ok(CMD_UPSERT, entry_bytes)

    def start(self, module_id: int, args: list[tuple[int, int]] | None = None) -> int:
        rpl = self.send_expect_ok(CMD_START, struct.pack("<I", module_id) + encode_args(args or []))
        return struct.unpack_from("<q", rpl, 0)[0]

    def stop(self, module_id: int, trans_flags: int = 0):
        self.send_expect_ok(CMD_STOP, struct.pack("<II", module_id, trans_flags))

    def switch(
        self,
        old_id: int,
        new_id: int,
        trans_flags: int = 0,
        args: list[tuple[int, int]] | None = None,
    ) -> int:
        pl = struct.pack("<III", old_id, new_id, trans_flags) + encode_args(args or [])
        rpl = self.send_expect_ok(CMD_SWITCH, pl)
        return struct.unpack("<q", rpl[:8])[0]

    def activate_set(self, ids: list[int], trans_flags: int) -> tuple[int, int]:
        pl = bytearray(struct.pack("<IB", trans_flags, len(ids)))
        for mid in ids:
            pl += struct.pack("<I", mid)
        rpl = self.send_expect_ok(CMD_ACTIVATE_SET, bytes(pl))
        return struct.unpack_from("<II", rpl, 0)

    def remove(self, module_id: int, remove_flags: int = REMOVE_AOT_CACHE):
        self.send_expect_ok(CMD_REMOVE, struct.pack("<IB", module_id, remove_flags))

    def call_export(self, module_id: int, func_name: str, args: list[tuple[int, int]] | None = None) -> int:
        fn = func_name.encode("utf-8")
        pl = struct.pack("<IB", module_id, len(fn)) + fn + encode_args(args or [])
        rpl = self.send_expect_ok(CMD_CALL_EXPORT, pl)
        return struct.unpack_from("<q", rpl, 0)[0]

    def reboot(self):
        self.send_expect_ok(CMD_REBOOT)

    def wait_for_ping(self, max_wait_s: float = 25.0):
        orig_timeout = self.timeout
        orig_socket_timeout = self.sock.gettimeout()
        # send_cmd uses self.timeout for its deadline, so the socket timeout
        # alone cannot bound a ping sent while the device is still rebooting.
        self.timeout = 1.0
        self.sock.settimeout(1.0)
        deadline = time.monotonic() + max_wait_s
        try:
            while time.monotonic() < deadline:
                try:
                    return self.ping()
                except (TimeoutError, socket.timeout, OSError):
                    time.sleep(0.3)
        finally:
            self.timeout = orig_timeout
            self.sock.settimeout(orig_socket_timeout)
        raise TimeoutError(f"Device did not come back within {max_wait_s}s after reboot")


def run_selftest(cli: CoapCtlClient):
    ver, sess = cli.ping()
    print(f"PING OK: proto_ver={ver} session={sess}")
    c = cli.caps()
    print(f"CAPS OK: exec={c['exec_caps']:#x} src={c['src_caps']:#x} feat={c['feat_caps']:#x}")
    s = cli.status()
    print(f"STATUS OK: active={s['active']} free_heap={s['free_heap']}")
    total, items = cli.list_modules()
    print(f"LIST OK: total={total} returned={len(items)}")
    print("COAP_CTL_SELFTEST=PASS")


def run_e2e_aot(cli: CoapCtlClient, espb_root: str):
    provider_path = os.path.join(espb_root, "tests", "aot_e2e_test", "bytecode", "contract_provider.jit.espb")
    consumer_path = os.path.join(espb_root, "tests", "aot_e2e_test", "bytecode", "contract_consumer.jit.espb")
    fib_path = os.path.join(espb_root, "modules", "qemu_seed", "11_fibonacci.jit.espb")

    with open(provider_path, "rb") as f:
        provider_bytes = f.read()
    with open(consumer_path, "rb") as f:
        consumer_bytes = f.read()
    with open(fib_path, "rb") as f:
        fib_bytes = f.read()

    # 1. Negative RFC 7252 CoAP checks
    code_crit, _ = cli.send_raw_coap(
        CMD_PING,
        content_format=COAP_CF_OCTET_STREAM,
        extra_options=[(15, b"\x01")],  # unknown odd/critical option
        retries=2,
    )
    assert code_crit == COAP_CODE_BAD_OPTION, f"Expected 4.02 (0x82), got {code_crit:#x}"

    code_bad_cf, _ = cli.send_raw_coap(CMD_PING, content_format=0, retries=2)
    assert code_bad_cf == COAP_CODE_UNSUP_CF, f"Expected 4.15 (0x8f) for CF=0, got {code_bad_cf:#x}"

    code_no_cf, _ = cli.send_raw_coap(CMD_PING, content_format=None, retries=2)
    assert code_no_cf == COAP_CODE_UNSUP_CF, f"Expected 4.15 (0x8f) for missing CF, got {code_no_cf:#x}"
    print("[01/neg-coap] 4.02 Bad Option & 4.15 Unsupported Content-Format verified")

    # 2. Negative authorization checks (sentinel 0xDEAD0001 rejected)
    _, _, st_up_deny, _ = cli.send_cmd(CMD_UPLOAD_BEGIN, struct.pack("<IIII", 0xDEAD0001, 1, 64, 0))
    assert st_up_deny == STATUS_UNAUTHORIZED, f"Expected UNAUTHORIZED on UPLOAD_BEGIN, got {st_up_deny:#x}"
    _, _, st_start_deny, _ = cli.send_cmd(CMD_START, struct.pack("<IB", 0xDEAD0001, 0))
    assert st_start_deny == STATUS_UNAUTHORIZED, f"Expected UNAUTHORIZED on START, got {st_start_deny:#x}"
    print("[02/neg-auth] Per-module fail-closed authorization verified")

    # 3. Clean initial state check
    caps0 = cli.caps()
    assert (caps0["exec_caps"] & 0x0C) == 0x0C, f"AOT caps missing: exec_caps={caps0['exec_caps']:#x}"
    assert caps0["aot_space"]["used_bytes"] == 0, f"Expected empty espb_aot, got {caps0['aot_space']}"
    st0 = cli.status()
    assert st0["active"] == 0, f"Expected active=0, got {st0['active']}"
    tot0, _ = cli.list_modules()
    assert tot0 == 0, f"Expected list total=0, got {tot0}"
    print(f"[03/init] Clean state verified (exec_caps={caps0['exec_caps']:#x}, free_heap={caps0['free_heap_bytes']})")

    # 4. Boot 1: upload -> AOT compile -> resident Contract execution
    prov_crc = cli.upload_module(0x2101, 1, provider_bytes)
    cons_crc = cli.upload_module(0x2102, 1, consumer_bytes)
    cli.upsert(pack_manifest_entry(
        0x2101, 1, prov_crc, order=1,
        role=ROLE_RESIDENT, exec_policy=EXEC_AOT_FORCE_RECOMPILE,
        source_mode=SRC_MMAP_ZERO_COPY, flags=FLAG_ENABLED | FLAG_AUTO_START,
        entry_name="app_main",
    ))
    cli.upsert(pack_manifest_entry(
        0x2102, 1, cons_crc, order=2,
        role=ROLE_RESIDENT, exec_policy=EXEC_AOT_FORCE_RECOMPILE,
        source_mode=SRC_MMAP_ZERO_COPY, flags=FLAG_ENABLED | FLAG_AUTO_START,
        depends_on=[0x2101], entry_name="app_main",
    ))
    ret_cons = cli.start(0x2102)
    ret_i32 = struct.unpack("<i", struct.pack("<q", ret_cons)[:4])[0]
    assert ret_i32 == 119, f"Expected consumer return 119, got {ret_i32}"

    st1 = cli.status()
    caps1 = cli.caps()
    assert st1["active"] == 2, f"Expected active=2, got {st1['active']}"
    assert caps1["aot_space"]["used_bytes"] > 0, "Expected compiled AOT blobs in espb_aot"
    tot1, items1 = cli.list_modules()
    assert tot1 == 2
    by_id1 = {it["module_id"]: it for it in items1}
    for mid in (0x2101, 0x2102):
        it = by_id1[mid]
        assert it["active_kind"] == SLOT_KIND_AOT, f"Module {mid:#x} not AOT active: {it}"
        want_pres = PRESENCE_IN_SRC | PRESENCE_IN_MANIFEST | PRESENCE_IS_ACTIVE | PRESENCE_HAS_AOT
        assert (it["presence_flags"] & want_pres) == want_pres, f"Unexpected presence for {mid:#x}: {it}"
    print(f"[04/aot-boot1] AOT compiled & executed (ret={ret_i32}, aot_used={caps1['aot_space']['used_bytes']}B)")

    # 5. CoAP responsiveness while modules remain active
    cli.ping()
    add_res = cli.call_export(0x2101, "contract_add", [(ARG_I32, 100), (ARG_I32, 23)])
    add_i32 = struct.unpack("<i", struct.pack("<q", add_res)[:4])[0]
    assert add_i32 == 123, f"Expected contract_add(100,23)=123, got {add_i32}"
    cli.ram_run(
        0x2201, 1, fib_bytes,
        role=ROLE_ONESHOT, exec_policy=EXEC_INTERP, entry_name="app_main",
        args=[(ARG_I32, 1), (ARG_U32, 0), (ARG_U32, 0)],
    )
    st_mid = cli.status()
    assert st_mid["active"] == 2, f"Expected active=2 after oneshot RAM run, got {st_mid['active']}"
    print("[05/responsive] PING + CALL_EXPORT + ONESHOT RAM_RUN succeeded while AOT slots active")

    # 6. Switch manifest policy to AOT_XIP_ONLY and reboot via CoAP
    cli.upsert(pack_manifest_entry(
        0x2101, 1, prov_crc, order=1,
        role=ROLE_RESIDENT, exec_policy=EXEC_AOT_XIP_ONLY,
        source_mode=SRC_MMAP_ZERO_COPY, flags=FLAG_ENABLED | FLAG_AUTO_START,
        entry_name="app_main",
    ))
    cli.upsert(pack_manifest_entry(
        0x2102, 1, cons_crc, order=2,
        role=ROLE_RESIDENT, exec_policy=EXEC_AOT_XIP_ONLY,
        source_mode=SRC_MMAP_ZERO_COPY, flags=FLAG_ENABLED | FLAG_AUTO_START,
        depends_on=[0x2101], entry_name="app_main",
    ))
    cli.reboot()
    print("[06/reboot] CMD_REBOOT acknowledged; waiting for Boot 2 AUTO_START...")
    time.sleep(0.8)
    cli.wait_for_ping(max_wait_s=30.0)

    # 7. Boot 2 verification: auto-started strictly from persisted AOT XIP
    st2 = cli.status()
    caps2 = cli.caps()
    assert st2["active"] == 2, f"Expected Boot 2 active=2, got {st2['active']}"
    assert caps2["aot_space"]["used_bytes"] == caps1["aot_space"]["used_bytes"], (
        f"AOT space changed across reboot: {caps1['aot_space']['used_bytes']} -> {caps2['aot_space']['used_bytes']}"
    )
    tot2, items2 = cli.list_modules()
    assert tot2 == 2
    by_id2 = {it["module_id"]: it for it in items2}
    for mid in (0x2101, 0x2102):
        it = by_id2[mid]
        assert it["exec_policy"] == EXEC_AOT_XIP_ONLY, f"Expected AOT_XIP_ONLY on {mid:#x}, got {it}"
        assert it["active_kind"] == SLOT_KIND_AOT, f"Boot 2 slot {mid:#x} not AOT: {it}"
        want_pres = PRESENCE_IN_SRC | PRESENCE_IN_MANIFEST | PRESENCE_IS_ACTIVE | PRESENCE_HAS_AOT
        assert (it["presence_flags"] & want_pres) == want_pres, f"Unexpected Boot 2 presence: {it}"

    add_res2 = cli.call_export(0x2101, "contract_add", [(ARG_I32, 7), (ARG_I32, 35)])
    add_i32_2 = struct.unpack("<i", struct.pack("<q", add_res2)[:4])[0]
    assert add_i32_2 == 42, f"Expected Boot 2 contract_add(7,35)=42, got {add_i32_2}"
    print(f"[07/aot-boot2] Boot 2 AUTO_START from espb_aot XIP verified (active={st2['active']}, call={add_i32_2})")

    # 8. Lifecycle: STOP, ACTIVATE_SET, bidirectional SWITCH, and clean cascade removal
    cli.stop(0x2102)
    assert cli.status()["active"] == 1
    started, stopped = cli.activate_set([0x2101, 0x2102], TRANS_STOP_OTHERS | TRANS_PERSIST | TRANS_ROLLBACK)
    assert started == 1 and stopped == 0, f"Unexpected activate_set counts: {started}/{stopped}"
    assert cli.status()["active"] == 2

    alt_crc = cli.upload_module(0x2103, 1, fib_bytes)
    cli.upsert(pack_manifest_entry(
        0x2103, 1, alt_crc, order=3,
        role=ROLE_RESIDENT, exec_policy=EXEC_INTERP,
        source_mode=SRC_MMAP_ZERO_COPY, flags=FLAG_ENABLED,
        entry_name="app_main",
    ))
    cli.switch(0x2102, 0x2103, TRANS_ROLLBACK, args=[(ARG_I32, 1), (ARG_U32, 0), (ARG_U32, 0)])
    assert cli.status()["active"] == 2
    _, sw_items = cli.list_modules()
    sw_by_id = {it["module_id"]: it for it in sw_items}
    assert sw_by_id[0x2102]["active_kind"] == 0 and sw_by_id[0x2103]["active_kind"] != 0, sw_by_id
    sw_back_ret = cli.switch(0x2103, 0x2102, TRANS_ROLLBACK)
    sw_back_i32 = struct.unpack("<i", struct.pack("<q", sw_back_ret)[:4])[0]
    assert sw_back_i32 == 119, f"Expected switch back return 119, got {sw_back_i32}"
    assert cli.status()["active"] == 2
    _, sw2_items = cli.list_modules()
    sw2_by_id = {it["module_id"]: it for it in sw2_items}
    assert sw2_by_id[0x2103]["active_kind"] == 0 and sw2_by_id[0x2102]["active_kind"] == SLOT_KIND_AOT, sw2_by_id
    cli.remove(0x2103, REMOVE_AOT_CACHE)

    cli.remove(0x2101, REMOVE_AOT_CACHE | REMOVE_CASCADE)
    cli.remove(0x2102, REMOVE_AOT_CACHE)
    st3 = cli.status()
    tot3, _ = cli.list_modules()
    assert st3["active"] == 0 and tot3 == 0, f"Cleanup incomplete: active={st3['active']} total={tot3}"
    print("[08/cleanup] STOP + ACTIVATE_SET + SWITCH + REMOVE_CASCADE verified")
    print("COAP_CTL_E2E_AOT=PASS")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=5683)
    ap.add_argument("--path", default="ctl")
    ap.add_argument("--espb-root", default=os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..")))
    ap.add_argument("cmd", choices=["ping", "caps", "status", "list", "selftest", "e2e-aot"])
    args = ap.parse_args()

    cli = CoapCtlClient(args.host, args.port, args.path)

    if args.cmd == "ping":
        ver, sess = cli.ping()
        print(f"PING OK: proto_ver={ver} session={sess}")
    elif args.cmd == "caps":
        c = cli.caps()
        print(f"CAPS OK: exec={c['exec_caps']:#x} src={c['src_caps']:#x} feat={c['feat_caps']:#x}")
    elif args.cmd == "status":
        s = cli.status()
        print(f"STATUS OK: active={s['active']} free_heap={s['free_heap']}")
    elif args.cmd == "list":
        total, items = cli.list_modules()
        print(f"LIST OK: total={total} returned={len(items)}")
    elif args.cmd == "selftest":
        run_selftest(cli)
    elif args.cmd == "e2e-aot":
        run_e2e_aot(cli, os.path.abspath(args.espb_root))


if __name__ == "__main__":
    sys.exit(main())

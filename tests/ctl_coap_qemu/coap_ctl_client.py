#!/usr/bin/env python3
"""Minimal CoAP v1 UDP client for espb_ctl_coap (used for QEMU & lab smoke tests)."""
import argparse
import os
import socket
import struct
import sys
import zlib

COAP_VER = 1
COAP_TYPE_CON = 0
COAP_TYPE_ACK = 2
COAP_CODE_POST = 0x02  # 0.02
COAP_OPT_URI_PATH = 11

CTL_MAGIC = b"EC"
CTL_VER = 1
CTL_TYPE_REQ = 1
CTL_TYPE_RESP = 2

CMD_PING = 0x01
CMD_CAPS = 0x02
CMD_STATUS = 0x03
CMD_LIST = 0x04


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


def encode_coap_post(mid: int, token: bytes, uri_path: str, payload: bytes) -> bytes:
    first = (COAP_VER << 6) | (COAP_TYPE_CON << 4) | (len(token) & 0x0F)
    out = bytearray(struct.pack("!BBH", first, COAP_CODE_POST, mid))
    out += token
    prev_opt = 0
    for seg in uri_path.strip("/").split("/"):
        sb = seg.encode("utf-8")
        delta = COAP_OPT_URI_PATH - prev_opt
        prev_opt = COAP_OPT_URI_PATH
        assert delta < 13 and len(sb) < 13
        out.append((delta << 4) | len(sb))
        out += sb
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


class CoapCtlClient:
    def __init__(self, host: str, port: int = 5683, uri_path: str = "ctl", timeout: float = 2.0):
        self.addr = (host, port)
        self.uri_path = uri_path
        self.timeout = timeout
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.settimeout(timeout)
        self._seq = 1
        self._mid = 1

    def send_cmd(self, cmd: int, payload: bytes = b""):
        seq = self._seq
        self._seq = (self._seq + 1) & 0xFFFF
        mid = self._mid
        self._mid = (self._mid + 1) & 0xFFFF
        token = os.urandom(4)
        frame = encode_ctl_frame(seq, cmd, payload)
        pkt = encode_coap_post(mid, token, self.uri_path, frame)
        for attempt in range(3):
            self.sock.sendto(pkt, self.addr)
            try:
                data, _ = self.sock.recvfrom(2048)
                code, rmid, rtok, rpl = decode_coap_response(data)
                if rmid == mid and rtok == token:
                    if code != 0x44:  # 2.04 Changed
                        raise RuntimeError(f"CoAP error code: {code:#x}")
                    return decode_ctl_response(rpl)
            except socket.timeout:
                if attempt == 2:
                    raise
        raise TimeoutError("No CoAP response")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=5683)
    ap.add_argument("--path", default="ctl")
    ap.add_argument("cmd", choices=["ping", "caps", "status", "list", "selftest"])
    args = ap.parse_args()

    cli = CoapCtlClient(args.host, args.port, args.path)
    if args.cmd in ("ping", "selftest"):
        _, _, st, pl = cli.send_cmd(CMD_PING)
        assert st == 0, f"PING failed: {st}"
        print(f"PING OK: proto_ver={pl[0]} session={pl[1]}")
    if args.cmd in ("caps", "selftest"):
        _, _, st, pl = cli.send_cmd(CMD_CAPS)
        assert st == 0 and len(pl) == 100, f"CAPS failed: st={st} len={len(pl)}"
        exec_caps, src_caps, feat_caps = struct.unpack_from("<III", pl, 0)
        print(f"CAPS OK: exec={exec_caps:#x} src={src_caps:#x} feat={feat_caps:#x}")
    if args.cmd in ("status", "selftest"):
        _, _, st, pl = cli.send_cmd(CMD_STATUS)
        assert st == 0 and len(pl) == 72, f"STATUS failed: st={st} len={len(pl)}"
        active, free_heap = struct.unpack_from("<II", pl, 0)
        print(f"STATUS OK: active={active} free_heap={free_heap}")
    if args.cmd in ("list", "selftest"):
        _, _, st, pl = cli.send_cmd(CMD_LIST)
        assert st == 0 and len(pl) >= 4, f"LIST failed: st={st} len={len(pl)}"
        total, count = struct.unpack_from("<HH", pl, 0)
        print(f"LIST OK: total={total} returned={count}")
    if args.cmd == "selftest":
        print("COAP_CTL_SELFTEST=PASS")


if __name__ == "__main__":
    sys.exit(main())

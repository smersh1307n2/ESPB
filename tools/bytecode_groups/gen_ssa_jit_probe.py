#!/usr/bin/env python3
"""Craft a tiny .espb module that exercises the SSA JIT opcodes the C
bytecode-group corpus cannot reach: 0x05 UNREACHABLE, 0x7B STORE.BOOL,
0x8E ADDR_OF, 0xA7-A9/AB/AD/AF/B0/B3-B5 conversions, 0xCC-0xD3 CMP.I64
and FC.00 MEMORY.INIT / FC.01 DATA.DROP / FC.05 ELEM.DROP."""
import struct
import sys


def func_body(flags, max_reg, nvr, code):
    return struct.pack("<BBHHH", flags, max_reg, 0, nvr, 0) + code


def f32(x):
    return struct.pack("<f", x)


def f64(x):
    return struct.pack("<d", x)


def conversions_and_cmp_i64():
    c = b""
    c += bytes([0x1A, 1]) + f32(100.0)          # LDC.F32 R1, 100.0
    c += bytes([0xA7, 2, 1])                    # CVT.F32.U64 R2, R1
    c += bytes([0x1A, 3]) + f32(-2.5)
    c += bytes([0xAB, 4, 3])                    # CVT.F32.I64 R4, R3
    c += bytes([0x1B, 5]) + f64(1.0e10)
    c += bytes([0xA9, 6, 5])                    # CVT.F64.U64 R6, R5
    c += bytes([0xA8, 7, 5])                    # CVT.F64.U32 R7, R5
    c += bytes([0xAD, 8, 5])                    # CVT.F64.I64 R8, R5
    c += bytes([0x18, 9]) + struct.pack("<I", 4000000000)
    c += bytes([0xAF, 10, 9])                   # CVT.U32.F64 R10, R9
    c += bytes([0x19, 11]) + struct.pack("<q", -5)
    c += bytes([0xB0, 12, 11])                  # CVT.U64.F32 R12, R11
    c += bytes([0xB5, 13, 11])                  # CVT.I64.F64 R13, R11
    c += bytes([0xB4, 14, 11])                  # CVT.I64.F32 R14, R11
    c += bytes([0x18, 15]) + struct.pack("<i", 12345)
    c += bytes([0xB3, 16, 15])                  # CVT.I32.F64 R16, R15
    for i, op in enumerate(range(0xCC, 0xD4)):
        c += bytes([op, 17 + i, 11, 11])        # CMP.I64 R17..R24, R11, R11
    c += bytes([0x20, 0, 17, 18])               # ADD.I32 R0, R17, R18
    c += bytes([0x0F])
    return func_body(0x43, 24, 32, c)           # LEAF|NO_SPILL|HOT


def store_bool_addr_of_bulk():
    c = b""
    c += bytes([0x18, 1]) + struct.pack("<I", 64)   # base ptr placeholder
    c += bytes([0x18, 2]) + struct.pack("<I", 1)    # value
    c += bytes([0x7B, 2, 1]) + struct.pack("<h", 4)  # STORE.BOOL [R1+4] = R2
    c += bytes([0x8E, 3, 2])                        # ADDR_OF R3, R2
    c += bytes([0xFC, 0x05]) + struct.pack("<I", 0)  # ELEM.DROP 0
    c += bytes([0xFC, 0x01]) + struct.pack("<I", 0)  # DATA.DROP 0
    c += bytes([0xFC, 0x00]) + struct.pack("<I", 0) + bytes([1, 2, 2])  # MEMORY.INIT
    c += bytes([0x20, 0, 2, 3])                     # ADD.I32 R0, R2, R3
    c += bytes([0x0F])
    return func_body(0x5B, 3, 8, c)  # LEAF|NO_SPILL|SIMPLE_CF|HOT|MEMORY


def unreachable_guard():
    c = b""
    c += bytes([0x18, 1]) + struct.pack("<i", 42)
    c += bytes([0x20, 0, 1, 1])
    c += bytes([0x05])                          # UNREACHABLE (not executed)
    c += bytes([0x0F])
    return func_body(0x41, 1, 4, c)             # LEAF|NO_SPILL|HOT


def build_module():
    bodies = [
        conversions_and_cmp_i64(),
        store_bool_addr_of_bulk(),
        unreachable_guard(),
    ]
    types = struct.pack("<I", 1) + bytes([0, 1, 0x05])  # () -> i32
    funcs = struct.pack("<I", len(bodies)) + b"".join(
        struct.pack("<H", 0) for _ in bodies
    )
    code = struct.pack("<I", len(bodies)) + b"".join(
        struct.pack("<I", len(b)) + b for b in bodies
    )

    sections = [
        (0x01, types),
        (0x03, funcs),
        (0x06, code),
    ]

    header_size = 18 + 12 * len(sections)
    offset = header_size
    entries = b""
    payload = b""
    for sid, data in sections:
        entries += struct.pack("<BBHII", sid, 0, 0, offset, len(data))
        payload += data
        offset += len(data)

    return struct.pack("<IIIIH", 0x42505345, 1, 0, 0, len(sections)) + entries + payload


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "/tmp/newops.espb"
    blob = build_module()
    with open(path, "wb") as fh:
        fh.write(blob)
    print(f"wrote {path} ({len(blob)} bytes)")


if __name__ == "__main__":
    main()

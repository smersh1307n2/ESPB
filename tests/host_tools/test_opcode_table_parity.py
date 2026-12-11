#!/usr/bin/env python3
"""Lock the shared JIT opcode operand table to the audit reference.

The C header components/espb/src/espb_jit_opcode_info.h is the single
authoritative operand-size table used by both JIT backends (Xtensa vreg-cache
scan, RISC-V block-map and SSA decoders). This test fails when the header and
the Python reference in audit_espb_opcodes.py drift apart, or when a
variable-length opcode (0x04 BR_TABLE, 0x09 CALL_IMPORT, 0xFC extended
prefix) is ever given a fixed operand size in the C table.
"""
from __future__ import annotations

import importlib.util
import re
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
HEADER_PATH = REPO_ROOT / "components" / "espb" / "src" / "espb_jit_opcode_info.h"
AUDIT_PATH = REPO_ROOT / "tests" / "host_tools" / "audit_espb_opcodes.py"

VARIABLE_LENGTH_OPCODES = (0x04, 0x09, 0xFC)


def _load_audit_reference() -> dict[int, int]:
    spec = importlib.util.spec_from_file_location("audit_espb_opcodes", AUDIT_PATH)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module.OPCODE_OPERANDS


def _load_c_table() -> list[int]:
    text = HEADER_PATH.read_text(encoding="utf-8")
    match = re.search(
        r"espb_jit_opcode_operand_table\[256\]\s*=\s*\{(.*?)\};", text, re.S
    )
    if match is None:
        raise AssertionError("operand table not found in espb_jit_opcode_info.h")
    body = match.group(1)
    values = [int(token, 16) for token in re.findall(r"0x[0-9A-Fa-f]+", body)]
    if len(values) != 256:
        raise AssertionError(
            f"expected 256 operand-table entries, found {len(values)}"
        )
    return values


class OpcodeTableParityTest(unittest.TestCase):
    def test_table_matches_audit_reference(self) -> None:
        c_table = _load_c_table()
        reference = _load_audit_reference()
        for opcode in range(256):
            expected = reference.get(opcode, 0xFF)
            self.assertEqual(
                c_table[opcode],
                expected,
                f"opcode 0x{opcode:02X}: C table says 0x{c_table[opcode]:02X}, "
                f"audit reference says 0x{expected:02X}",
            )

    def test_variable_length_opcodes_are_unknown(self) -> None:
        c_table = _load_c_table()
        for opcode in VARIABLE_LENGTH_OPCODES:
            self.assertEqual(
                c_table[opcode],
                0xFF,
                f"opcode 0x{opcode:02X} is variable length and must stay 0xFF",
            )

if __name__ == "__main__":
    unittest.main()

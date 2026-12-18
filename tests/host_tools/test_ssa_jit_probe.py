#!/usr/bin/env python3
from __future__ import annotations

import struct
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools" / "bytecode_groups"
sys.path.insert(0, str(TOOLS_DIR))

from gen_ssa_jit_probe import build_module  # noqa: E402
sys.path.insert(0, str(REPO_ROOT / "tests" / "host_tools"))

from audit_espb_opcodes import decode_instruction_stream  # noqa: E402


class SsaJitProbeModuleTests(unittest.TestCase):
    def setUp(self) -> None:
        self.blob = build_module()

    def test_module_header(self) -> None:
        magic, version, flags, features, nsec = struct.unpack_from("<IIIIH", self.blob, 0)
        self.assertEqual(magic, 0x42505345)
        self.assertEqual(version, 1)
        self.assertEqual(flags, 0)
        self.assertEqual(features, 0)
        self.assertEqual(nsec, 3)

    def test_code_section_has_three_functions(self) -> None:
        code_offset = None
        cursor = 18
        for _ in range(3):
            sid, _, _, off, size = struct.unpack_from("<BBHII", self.blob, cursor)
            cursor += 12
            if sid == 0x06:
                code_offset = (off, size)
        self.assertIsNotNone(code_offset)
        code = self.blob[code_offset[0]:code_offset[0] + code_offset[1]]
        count, = struct.unpack_from("<I", code, 0)
        self.assertEqual(count, 3)

    def test_probe_covers_target_opcodes(self) -> None:
        code_offset = None
        cursor = 18
        for _ in range(3):
            sid, _, _, off, size = struct.unpack_from("<BBHII", self.blob, cursor)
            cursor += 12
            if sid == 0x06:
                code_offset = (off, size)
        code = self.blob[code_offset[0]:code_offset[0] + code_offset[1]]
        pos = 4
        stream = b""
        for _ in range(3):
            length, = struct.unpack_from("<I", code, pos)
            stream += code[pos + 4 + 8:pos + 4 + length]
            pos += 4 + length

        primary, extended, _ = decode_instruction_stream(stream)

        for op in (0x05, 0x7B, 0x8E, 0xA7, 0xA8, 0xA9, 0xAB, 0xAD,
                   0xAF, 0xB0, 0xB3, 0xB4, 0xB5, 0xCC, 0xCD, 0xCE,
                   0xCF, 0xD0, 0xD1, 0xD2, 0xD3):
            self.assertGreater(
                primary.get(op, 0), 0, f"probe module misses opcode 0x{op:02X}"
            )
        for sub in (0x00, 0x01, 0x05):
            self.assertGreater(
                extended.get(sub, 0), 0, f"probe module misses 0xFC.{sub:02X}"
            )

    def test_written_file_matches_builder(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "probe.espb"
            import subprocess
            result = subprocess.run(
                [sys.executable, str(TOOLS_DIR / "gen_ssa_jit_probe.py"), str(path)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(path.read_bytes(), self.blob)


if __name__ == "__main__":
    unittest.main()

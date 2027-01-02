#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for the per-device EFI/DARWIN/IDENTITY.BIN installer tool."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


TOOL = Path(__file__).resolve().parents[1] / "baldur-identity.py"


class IdentityToolTests(unittest.TestCase):
    def run_tool(self, *args):
        return subprocess.run([sys.executable, str(TOOL), *args], capture_output=True, text=True)

    def test_ensure_generates_once_then_reuses_exact_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "private" / "IDENTITY.BIN"
            first = self.run_tool("ensure", "-o", str(path))
            self.assertEqual(first.returncode, 0, first.stderr)
            original = path.read_bytes()
            self.assertEqual(len(original), 64)
            self.assertEqual(original[:4], b"DRID")
            if os.name == "posix":
                self.assertEqual(path.stat().st_mode & 0o777, 0o600)
            second = self.run_tool("ensure", "-o", str(path))
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("Reusing", second.stdout)
            self.assertEqual(path.read_bytes(), original)
            self.assertFalse(Path(str(path) + ".new").exists())

    def test_generate_refuses_to_replace_an_existing_identity(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "IDENTITY.BIN"
            self.assertEqual(self.run_tool("ensure", "-o", str(path)).returncode, 0)
            original = path.read_bytes()
            result = self.run_tool("generate", "-o", str(path))
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(path.read_bytes(), original)

    def test_ensure_rejects_an_invalid_existing_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "IDENTITY.BIN"
            path.write_bytes(b"not an identity")
            result = self.run_tool("ensure", "-o", str(path))
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(path.read_bytes(), b"not an identity")


if __name__ == "__main__":
    unittest.main()

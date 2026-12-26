"""The public entry point must be usable without a display or a copy of the game."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

PROGRAM = Path(sys.argv.pop(1)).resolve()


class EntryTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.work = Path(folder.name)
        self.data = self.work / "Library 日本" / "recompdata"

    def run_program(self, *args):
        return subprocess.run(
            [PROGRAM, *args], capture_output=True, encoding="utf-8", timeout=10, cwd=self.work,
            env={**os.environ, "RECOMPLAUNCHER": "1", "RECOMPLAUNCHER_DATA": str(self.data),
                 "DISPLAY": "", "WAYLAND_DISPLAY": ""})

    def test_prepare_without_input(self):
        result = self.run_program("--prepare")
        self.assertEqual(result.returncode, 20)
        self.assertIn("wrong-input game ", result.stdout)
        self.assertNotIn("progress 1 ", result.stdout)

    def test_invalid_unicode_path_and_wrong_disc(self):
        iso = self.work / "My disc É.iso"
        iso.write_bytes(b"wrong disc")
        for path in (iso, self.work / "missing"):
            result = self.run_program("--prepare", f"--game={path}")
            self.assertEqual(result.returncode, 20)
            self.assertIn("wrong-input game ", result.stdout)
            self.assertFalse((self.data / "game").exists())
            self.assertFalse((self.work / "recompdata").exists())
        self.assertEqual(iso.read_bytes(), b"wrong disc")

    def test_play_without_input_never_opens_a_picker(self):
        result = self.run_program()
        self.assertEqual(result.returncode, 20)
        self.assertIn("Easy Setup", result.stderr)

    def test_data_paths_cannot_be_overridden(self):
        result = self.run_program("--app.user_root=elsewhere")
        self.assertEqual(result.returncode, 2)
        self.assertIn("Unknown", result.stderr)
        self.assertFalse((self.work / "elsewhere").exists())

    def test_help_has_no_side_effects(self):
        result = self.run_program("--help")
        self.assertEqual(result.returncode, 0)
        self.assertIn("--prepare", result.stdout)
        self.assertFalse(self.data.exists())


if __name__ == "__main__":
    unittest.main()

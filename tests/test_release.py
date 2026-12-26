"""Contracts shared by Easy Setup, native imports and portable downloads."""

import json
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]


class LauncherTest(unittest.TestCase):
    def setUp(self):
        self.manifest = json.loads((ROOT / "recomplauncher.json").read_text(encoding="utf-8"))

    def test_inputs_match_game(self):
        game, = self.manifest["inputs"]
        identity = json.loads((ROOT / "config/supported-game.json").read_text(encoding="utf-8"))
        self.assertEqual(game["id"], "game")
        self.assertEqual(game["check"]["ids"], [identity["title_id"]])
        self.assertIn(identity["media_id"], game["help"])
        self.assertEqual(game["formats"], [{"type": "file", "extensions": ["iso"]}, {"type": "folder"}])

    def test_setup_and_play(self):
        prepare = self.manifest["prepare"]
        self.assertEqual(prepare["program"], self.manifest["start"]["program"])
        self.assertEqual(prepare["program"], ["N3.exe", "Ninety-Nine-Nights-Recomp-linux-x86_64.AppImage", "N3"])
        self.assertEqual(prepare["args"], ["--prepare", "--game={input:game}"])
        self.assertTrue(prepare["keeps_copy"])
        self.assertIn("{data}/game/.n3-ready", prepare["done"])
        self.assertIn("{data}/game/default.xex", prepare["done"])
        self.assertEqual(self.manifest["saves"], ["{data}/user"])
        self.assertEqual(set(self.manifest["exit_codes"]), {"2", "20", "21", "75"})

    def test_project_metadata(self):
        meta = json.loads((ROOT / ".recomp.json").read_text(encoding="utf-8"))
        self.assertEqual(meta["project"], self.manifest["name"])
        self.assertEqual(meta["targets"], ["Windows", "Linux"])
        self.assertEqual(self.manifest["repo"], "djultra64/Ninety-Nine-Nights-Recomp")
        self.assertIn("d3d12", self.manifest["system"]["windows"]["graphics"])
        self.assertIn("vulkan", self.manifest["system"]["linux"]["graphics"])


class ReleaseFilesTest(unittest.TestCase):
    def test_release_docs_and_downloads(self):
        from tools import package_release as package
        readme = (ROOT / "README.md").read_text(encoding="utf-8")
        for path in package.DOCUMENTS:
            self.assertTrue((ROOT / path).is_file(), path)
        for suffix in ["windows-x64.zip", "linux-x86_64.AppImage", "linux-x86_64.tar.gz"]:
            self.assertIn(package.asset(suffix), readme)
        self.assertIn("40", readme)
        self.assertIn("5D48689C", readme)
        self.assertIn("https://recomplauncher.com/", readme)

    def test_inputs_are_explicit(self):
        from tools import package_release as package
        for system, count in (("windows", 18), ("linux", 17)):
            payload = package.runtime_names(system)
            self.assertEqual(len(set(payload)), count)
            self.assertIn("n3_recomp.exe" if system == "windows" else "n3_recomp", payload)
            for path in payload:
                self.assertEqual(Path(path).name, path)
                self.assertNotIn("Tracy", path)
                self.assertNotIn("glue", path)
        with self.assertRaises(ValueError):
            package.runtime_names("unknown")

    def test_unsafe_or_unlisted_files_fail_validation(self):
        from tools import package_release as package
        for name in ("../N3.exe", "runtime/../N3.exe", "default.xex", "private.bin",
                     "runtime/anything.dll", "user/player", "logs/run.log", "game/data/Menu/a.uitb",
                     "licenses/FFmpeg/extra.cpp", "runtime/TracyClient.dll", "runtime/rexglue.exe"):
            with self.subTest(file=name), self.assertRaises(ValueError):
                package.validate_name(name, "windows")

    def test_runtime_architecture(self):
        from tools import package_release as package
        import tempfile
        with tempfile.TemporaryDirectory() as folder:
            bad_binary = Path(folder) / "fake.exe"
            for data in (b"XEX2", b"MZ", b"\x7fELF" + bytes(90), bytes(200)):
                bad_binary.write_bytes(data)
                for kind in ("windows", "linux"):
                    with self.assertRaises(ValueError):
                        package.validate_binary(bad_binary, kind)

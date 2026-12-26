"""The game folder next to the built program is a link to the prepared data:
nothing is copied, and neither the build nor a clean-up may delete through it."""

import contextlib
import io
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

from tools.link_game_data import link_game_data, link_target

SCRIPT = Path(__file__).resolve().parent.parent / 'tools' / 'link_game_data.py'


class LinkGameDataTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        # Spaces and non-ASCII, as a player's folder may have.
        self.root = Path(tmp.name).resolve() / 'N3 test 日本'
        self.data = self.root / 'game-with-video-options'
        self.build = self.root / 'out' / 'build'
        self.link = self.build / 'game'
        self.fill(self.data, 'prepared')
        self.build.mkdir(parents=True)

    def fill(self, folder, text):
        (folder / 'data').mkdir(parents=True)
        (folder / 'default.xex').write_text(text)
        (folder / 'data' / 'file').write_text(text)

    def assertIntact(self, folder, text):
        self.assertEqual((folder / 'default.xex').read_text(), text)
        self.assertEqual((folder / 'data' / 'file').read_text(), text)

    def test_the_build_gets_a_link_and_no_copy(self):
        link_game_data(self.data, self.link)
        self.assertIsNotNone(link_target(self.link))
        self.assertTrue(os.path.samefile(self.link, self.data))
        (self.data / 'later').write_text('written after linking')
        self.assertEqual((self.link / 'later').read_text(), 'written after linking')

    def test_building_again_keeps_the_link(self):
        link_game_data(self.data, self.link)
        link_game_data(self.data, self.link)
        self.assertTrue(os.path.samefile(self.link, self.data))
        self.assertIntact(self.data, 'prepared')

    def test_a_link_to_other_data_is_moved_without_touching_that_data(self):
        other = self.root / 'other'
        self.fill(other, 'other')
        link_game_data(other, self.link)
        link_game_data(self.data, self.link)
        self.assertTrue(os.path.samefile(self.link, self.data))
        self.assertIntact(other, 'other')

    def test_a_link_whose_data_is_gone_is_replaced(self):
        gone = self.root / 'gone'
        gone.mkdir()
        link_game_data(gone, self.link)
        gone.rmdir()
        link_game_data(self.data, self.link)
        self.assertTrue(os.path.samefile(self.link, self.data))

    def test_a_game_folder_put_there_by_hand_is_left_alone(self):
        self.fill(self.link, 'the player\'s own')
        with contextlib.redirect_stdout(io.StringIO()) as said:
            link_game_data(self.data, self.link)
        self.assertIn('is left as it is', said.getvalue())
        self.assertIsNone(link_target(self.link))
        self.assertIntact(self.link, 'the player\'s own')
        self.assertIntact(self.data, 'prepared')

    def test_a_file_in_the_way_is_an_error(self):
        self.link.write_text('not a folder')
        with self.assertRaisesRegex(OSError, 'not a folder'):
            link_game_data(self.data, self.link)
        self.assertEqual(self.link.read_text(), 'not a folder')
        self.assertIntact(self.data, 'prepared')

    def test_a_link_to_a_file_in_the_way_is_an_error(self):
        # Where file links cannot be made, an ordinary file stands for one.
        self.link.write_text('what the link leads to')
        with mock.patch('tools.link_game_data.link_target', return_value='elsewhere'):
            with self.assertRaisesRegex(OSError, 'not a folder'):
                link_game_data(self.data, self.link)
        self.assertEqual(self.link.read_text(), 'what the link leads to')

    def test_a_symbolic_link_to_a_file_is_left_and_reported(self):
        file = self.root / 'a file'
        file.write_text('kept')
        try:
            os.symlink(file, self.link)
        except OSError:
            self.skipTest('symbolic links need a privilege here')
        with self.assertRaisesRegex(OSError, 'not a folder'):
            link_game_data(self.data, self.link)
        self.assertIsNotNone(link_target(self.link))
        self.assertEqual(file.read_text(), 'kept')

    def test_nothing_is_made_inside_game_data(self):
        # The data folder is already a link into prepared or imported data.
        originals = self.root / 'originals'
        self.fill(originals, 'original')
        for inside in (self.data, originals, originals / 'data'):
            with self.subTest(inside=inside.name):
                folder = self.build / f'recompdata {inside.name}'
                link_game_data(inside, folder)
                before = sorted(inside.rglob('*'))
                for link in (folder / 'game', folder / 'deeper' / 'game'):
                    with self.assertRaisesRegex(OSError, 'inside the game data'):
                        link_game_data(self.data, link)
                self.assertEqual(sorted(inside.rglob('*')), before)

    def test_the_data_folder_around_the_link_is_created(self):
        link = self.build / 'recompdata' / 'game'
        link_game_data(self.data, link)
        self.assertTrue(os.path.samefile(link, self.data))
        shutil.rmtree(self.root / 'out')
        self.assertIntact(self.data, 'prepared')

    def test_missing_data_creates_nothing(self):
        with self.assertRaisesRegex(OSError, 'prepared game data'):
            link_game_data(self.root / 'missing', self.link)
        self.assertFalse(os.path.lexists(self.link))

    def test_deleting_the_build_folder_keeps_the_data(self):
        link_game_data(self.data, self.link)
        shutil.rmtree(self.root / 'out')
        self.assertIntact(self.data, 'prepared')

    @unittest.skipUnless(shutil.which('cmake'), 'CMake is not on the PATH')
    def test_cmake_removing_the_build_folder_keeps_the_data(self):
        link_game_data(self.data, self.link)
        subprocess.run(['cmake', '-E', 'rm', '-r', '-f', str(self.root / 'out')], check=True)
        self.assertFalse((self.root / 'out').exists())
        self.assertIntact(self.data, 'prepared')

    def test_the_script_reports_what_it_could_not_do(self):
        command = [sys.executable, str(SCRIPT)]
        self.assertEqual(subprocess.run([*command, str(self.data), str(self.link)]).returncode, 0)
        self.assertTrue(os.path.samefile(self.link, self.data))
        failed = subprocess.run([*command, str(self.root / 'missing'), str(self.link)],
                                capture_output=True)
        self.assertEqual(failed.returncode, 1)
        self.assertIn(b'prepared game data', failed.stderr)
        self.assertTrue(os.path.samefile(self.link, self.data))


if __name__ == '__main__':
    unittest.main()

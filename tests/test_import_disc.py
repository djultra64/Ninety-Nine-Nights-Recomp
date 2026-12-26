import hashlib
import os
from pathlib import Path
import shutil
import struct
import tempfile
import unittest
from unittest import mock
import zipfile

from tools.import_disc import DiscImportError, import_disc, import_game_directory
from tools.xex_identity import inspect_xex


def fake_xex():
    data = bytearray(80)
    data[:4] = b'XEX2'
    struct.pack_into('>I', data, 20, 1)
    struct.pack_into('>II', data, 24, 0x00040006, 32)
    struct.pack_into('>IIII', data, 32, 0x5D48689C, 3, 3, 0x4D5307DB)
    return bytes(data)


@unittest.skipIf(os.name == 'nt', 'test extractor uses a POSIX shebang')
class ImportDiscTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.local = self.root / 'local'
        self.local.mkdir()
        self.iso = self.root / 'disc.iso'
        self.iso.write_bytes(b'valid synthetic disc')
        self.expected = inspect_xex(fake_xex())
        self.expected.update(iso_sha256=hashlib.sha256(self.iso.read_bytes()).hexdigest(),
                             iso_size=self.iso.stat().st_size)
        self.source_xex = self.root / 'source.xex'
        self.source_xex.write_bytes(fake_xex())
        self.extractor = self.root / 'fake-extract-xiso'
        self.extractor.write_text(
            '#!/usr/bin/env python3\nimport pathlib,shutil,sys\n'
            'out=pathlib.Path(sys.argv[sys.argv.index("-d")+1])\n'
            f'shutil.copyfile({str(self.source_xex)!r}, out/"default.xex")\n')
        self.extractor.chmod(0o755)
        self.destination = self.local / 'game'

    def test_valid_iso_imports_to_new_private_directory(self):
        result = import_disc(self.iso, self.destination, self.local, self.extractor, self.expected)
        self.assertEqual(result, self.destination)
        self.assertEqual((result / 'default.xex').read_bytes(), fake_xex())
        self.assertFalse((result / '.n3-import-incomplete').exists())

    def test_valid_zip_imports_and_checks_crc_and_hash(self):
        archive = self.root / 'disc.zip'
        with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED) as z:
            z.writestr('Disc with spaces.iso', self.iso.read_bytes())
        result = import_disc(archive, self.destination, self.local, self.extractor, self.expected)
        self.assertTrue((result / 'default.xex').is_file())

    def test_rejects_unsafe_zip_name_before_extraction(self):
        archive = self.root / 'bad.zip'
        with zipfile.ZipFile(archive, 'w') as z:
            z.writestr('../outside.iso', self.iso.read_bytes())
        with self.assertRaises(DiscImportError):
            import_disc(archive, self.destination, self.local, self.extractor, self.expected)
        self.assertFalse(self.destination.exists())

    def test_rejects_wrong_hash_and_existing_or_outside_destination(self):
        self.iso.write_bytes(b'incorrect data')
        with self.assertRaises(DiscImportError):
            import_disc(self.iso, self.destination, self.local, self.extractor, self.expected)
        self.assertFalse(self.destination.exists())
        self.destination.mkdir()
        (self.destination / 'keep').write_text('user data')
        with self.assertRaises(DiscImportError):
            import_disc(self.iso, self.destination, self.local, self.extractor, self.expected)
        self.assertEqual((self.destination / 'keep').read_text(), 'user data')
        with self.assertRaises(DiscImportError):
            import_disc(self.iso, self.root / 'outside', self.local, self.extractor, self.expected)

    def test_wrong_extracted_xex_is_left_incomplete(self):
        self.source_xex.write_bytes(fake_xex() + b'wrong')
        with self.assertRaises(DiscImportError):
            import_disc(self.iso, self.destination, self.local, self.extractor, self.expected)
        self.assertTrue((self.destination / '.n3-import-incomplete').is_file())


class DirectoryImportTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.local = self.root / 'local'
        self.local.mkdir()
        self.expected = inspect_xex(fake_xex())
        self.source_xex = self.root / 'source.xex'
        self.source_xex.write_bytes(fake_xex())
        self.destination = self.local / 'game'

    def test_imports_verified_extracted_directory_without_changing_source(self):
        source = self.root / 'Extracted game É'
        (source / 'media').mkdir(parents=True)
        (source / 'default.xex').write_bytes(fake_xex())
        (source / 'media' / 'dato.bin').write_bytes(b'contenido')
        result = import_game_directory(source, self.destination, self.local, self.expected)
        self.assertEqual((result / 'media' / 'dato.bin').read_bytes(), b'contenido')
        self.assertEqual((source / 'default.xex').read_bytes(), fake_xex())
        self.assertFalse((result / '.n3-import-incomplete').exists())

    def test_rejects_wrong_folder_before_creating_destination(self):
        source = self.root / 'bad'
        source.mkdir()
        (source / 'default.xex').write_bytes(fake_xex() + b'wrong')
        with self.assertRaises(DiscImportError):
            import_game_directory(source, self.destination, self.local, self.expected)
        self.assertFalse(self.destination.exists())

    @unittest.skipIf(os.name == 'nt', 'creating symlinks may require Windows privileges')
    def test_rejects_symlink_and_source_destination_overlap(self):
        source = self.local / 'source'
        source.mkdir()
        (source / 'default.xex').write_bytes(fake_xex())
        (source / 'link').symlink_to(self.source_xex)
        with self.assertRaises(DiscImportError):
            import_game_directory(source, self.destination, self.local, self.expected)
        self.assertFalse(self.destination.exists())
        (source / 'link').unlink()
        with self.assertRaises(DiscImportError):
            import_game_directory(source, source / 'copy', self.local, self.expected)
        self.assertFalse((source / 'copy').exists())

    def test_failed_copy_keeps_incomplete_marker_and_original(self):
        source = self.root / 'source'
        source.mkdir()
        (source / 'default.xex').write_bytes(fake_xex())
        with mock.patch('tools.import_disc.shutil.copyfileobj', side_effect=OSError('disk full')):
            with self.assertRaises(DiscImportError):
                import_game_directory(source, self.destination, self.local, self.expected)
        self.assertTrue((self.destination / '.n3-import-incomplete').is_file())
        self.assertEqual((source / 'default.xex').read_bytes(), fake_xex())

    def test_rejects_source_traversal_errors_before_creating_destination(self):
        source = self.root / 'source'
        source.mkdir()
        (source / 'default.xex').write_bytes(fake_xex())
        def failed_walk(path, *, followlinks, onerror=None):
            if onerror:
                onerror(OSError('cannot inspect a directory'))
            return iter(())
        with mock.patch('tools.import_disc.os.walk', side_effect=failed_walk):
            with self.assertRaises(DiscImportError):
                import_game_directory(source, self.destination, self.local, self.expected)
        self.assertFalse(self.destination.exists())

    def test_rejects_source_file_changed_during_copy(self):
        source = self.root / 'source'
        source.mkdir()
        (source / 'default.xex').write_bytes(fake_xex())
        data = source / 'data.bin'
        data.write_bytes(b'original')
        real_copy = shutil.copyfileobj
        def copy_then_change(src, dst, length):
            real_copy(src, dst, length)
            if os.fstat(src.fileno()).st_ino == data.stat().st_ino:
                with data.open('ab') as changed:
                    changed.write(b'changed')
        with mock.patch('tools.import_disc.shutil.copyfileobj', side_effect=copy_then_change):
            with self.assertRaises(DiscImportError):
                import_game_directory(source, self.destination, self.local, self.expected)
        self.assertTrue((self.destination / '.n3-import-incomplete').exists())


if __name__ == '__main__':
    unittest.main()

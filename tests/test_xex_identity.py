import hashlib
import struct
import unittest
from pathlib import Path

from tools.xex_identity import IdentityError, inspect_xex, require_supported, read_bounded


def fake_xex():
    header = bytearray(80)
    header[:4] = b'XEX2'
    struct.pack_into('>I', header, 20, 1)
    struct.pack_into('>II', header, 24, 0x00040006, 32)
    struct.pack_into('>IIII', header, 32, 0x5D48689C, 3, 3, 0x4D5307DB)
    return bytes(header)


class XexIdentityTest(unittest.TestCase):
    @unittest.skipUnless(Path('/dev/zero').exists(), 'requires a non-regular device')
    def test_non_regular_device_is_rejected_without_reading(self):
        with self.assertRaises(IdentityError):
            read_bounded(Path('/dev/zero'))

    def test_reads_execution_identity_and_hash(self):
        data = fake_xex()
        identity = inspect_xex(data)
        self.assertEqual(identity['title_id'], '4D5307DB')
        self.assertEqual(identity['media_id'], '5D48689C')
        self.assertEqual(identity['version'], '00000003')
        self.assertEqual(identity['base_version'], '00000003')
        self.assertEqual(identity['sha256'], hashlib.sha256(data).hexdigest())

    def test_rejects_changed_bytes_even_if_metadata_is_identical(self):
        data = fake_xex()
        expected = inspect_xex(data)
        require_supported(data, expected)
        changed = bytearray(data)
        changed[-1] = 1
        with self.assertRaisesRegex(IdentityError, 'unsupported'):
            require_supported(bytes(changed), expected)

    def test_rejects_short_invalid_or_inconsistent_headers(self):
        for raw in (b'', b'XEX2', b'NOPE' + fake_xex()[4:], fake_xex()[:30]):
            with self.subTest(size=len(raw)), self.assertRaises(IdentityError):
                inspect_xex(raw)
        data = bytearray(fake_xex())
        struct.pack_into('>I', data, 20, 0xFFFFFFFF)
        with self.assertRaises(IdentityError):
            inspect_xex(bytes(data))
        data = bytearray(fake_xex())
        struct.pack_into('>I', data, 28, len(data) - 8)
        with self.assertRaises(IdentityError):
            inspect_xex(bytes(data))

    def test_missing_or_duplicate_execution_header_is_rejected(self):
        data = bytearray(fake_xex())
        struct.pack_into('>I', data, 24, 0x00040007)
        with self.assertRaises(IdentityError):
            inspect_xex(bytes(data))
        data = bytearray(fake_xex())
        struct.pack_into('>I', data, 20, 2)
        struct.pack_into('>II', data, 32, 0x00040006, 48)
        with self.assertRaises(IdentityError):
            inspect_xex(bytes(data))


if __name__ == '__main__':
    unittest.main()

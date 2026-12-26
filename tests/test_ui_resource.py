import struct
import sys
import unittest
from pathlib import Path


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))

try:
    import ui_resource
except ModuleNotFoundError:
    ui_resource = None


def word(value):
    return struct.pack(">I", value)


def sample():
    # Small synthetic token stream; no original game data is embedded here.
    return b"".join([
        word(2),
        word(3), word(6), b"WIDTH\0", word(8), word(0),
        word(5), word(1280), word(8), word(0),
        word(1), word(14), b"Menu\\test.uit\0", word(0),
    ])


class ResourceRoundTripTests(unittest.TestCase):
    def setUp(self):
        self.assertIsNotNone(ui_resource, "UI resource reader/writer must exist")

    def test_reads_token_values_and_source_path(self):
        doc = ui_resource.decode(sample())
        self.assertEqual(doc.tokens[0], ui_resource.Token(3, b"WIDTH", 8, 0))
        self.assertEqual(doc.tokens[1], ui_resource.Token(5, 1280, 8, 0))
        self.assertEqual(doc.sources, (b"Menu\\test.uit",))

    def test_encodes_unmodified_stream_identically(self):
        data = sample()
        self.assertEqual(ui_resource.encode(ui_resource.decode(data)), data)

    def test_updates_number_without_changing_other_bytes(self):
        doc = ui_resource.decode(sample())
        tokens = list(doc.tokens)
        tokens[1] = tokens[1]._replace(value=1920)
        out = ui_resource.encode(doc._replace(tokens=tuple(tokens)))
        changed = ui_resource.decode(out)
        self.assertEqual(changed.tokens[1].value, 1920)
        self.assertEqual(changed.tokens[0], doc.tokens[0])
        self.assertEqual(changed.sources, doc.sources)

    def test_preserves_non_utf8_string_bytes(self):
        data = sample().replace(b"WIDTH\0", b"\xffIDTH\0")
        self.assertEqual(ui_resource.encode(ui_resource.decode(data)), data)

    def test_rejects_unknown_token_and_invalid_strings(self):
        bad_type = sample()[:4] + word(99) + sample()[8:]
        no_terminator = sample().replace(b"WIDTH\0", b"WIDTH!")
        embedded_nul = sample().replace(b"WIDTH\0", b"WI\0TH\0")
        for data in (bad_type, no_terminator, embedded_nul):
            with self.subTest(data=data), self.assertRaises(ValueError):
                ui_resource.decode(data)

    def test_rejects_truncated_and_trailing_data(self):
        for data in (sample()[:-1], sample() + b"x"):
            with self.subTest(length=len(data)), self.assertRaises(ValueError):
                ui_resource.decode(data)

    def test_rejects_unrepresentable_token_value(self):
        doc = ui_resource.decode(sample())
        for value in (-1, 2**32):
            tokens = list(doc.tokens)
            tokens[1] = tokens[1]._replace(value=value)
            with self.subTest(value=value), self.assertRaises(ValueError):
                ui_resource.encode(doc._replace(tokens=tuple(tokens)))

    def test_rejects_missing_source_index(self):
        data = sample()
        # First token's source index starts after WIDTH's length, data and line.
        bad = data[:22] + word(1) + data[26:]
        with self.assertRaisesRegex(ValueError, "source index"):
            ui_resource.decode(bad)
        doc = ui_resource.decode(data)
        tokens = list(doc.tokens)
        tokens[0] = tokens[0]._replace(source_index=1)
        with self.assertRaisesRegex(ValueError, "source index"):
            ui_resource.encode(doc._replace(tokens=tuple(tokens)))


if __name__ == "__main__":
    unittest.main()

"""The frame pacing hooks of the recompiled game stay where the pacing needs them."""

import re
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# address: (hook, registers, jump address, after the instruction)
EXPECTED = {
    0x82240488: ('N3ObserveFrameClock', ['r31'], None, False),
    0x822407D8: ('N3SkipFrameWait', ['r26'], 0x82240824, False),
    0x82240808: ('N3SleepBeforeDeadline', ['r3'], None, False),
    0x823AA3C4: ('N3SelectPresentInterval', ['r10', 'r31'], None, True),
}


class FrameRateHooksTest(unittest.TestCase):
    def setUp(self):
        with (ROOT / 'config/recomp/verified-functions.toml').open('rb') as stream:
            self.hooks = tomllib.load(stream).get('midasm_hook', [])

    def test_every_hook_is_in_its_place(self):
        found = {hook['address']: (hook['name'], hook.get('registers', []),
                                   hook.get('jump_address_on_true'),
                                   hook.get('after_instruction', False))
                 for hook in self.hooks}
        self.assertEqual(found, EXPECTED)
        self.assertEqual(len(self.hooks), len(EXPECTED))

    def test_the_hook_file_defines_exactly_the_configured_hooks(self):
        source = (ROOT / 'src/recomp/frame_rate_hooks.cpp').read_text(encoding='utf-8')
        defined = set(re.findall(r'^(?:void|bool) (N3\w+)\(', source, re.MULTILINE))
        self.assertEqual(defined, {hook['name'] for hook in self.hooks})


if __name__ == '__main__':
    unittest.main()

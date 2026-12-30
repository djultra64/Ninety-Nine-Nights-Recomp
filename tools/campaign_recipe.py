#!/usr/bin/env python3
"""Identify the campaign preparer of a build and put it beside the program.

The key covers the preparer's own source and the game it reads. The program
only draws a campaign folder made under its key, so any change to the preparer
makes a new one. The scene format alone does not tell two preparers apart.
"""

from __future__ import annotations

import argparse
import hashlib
from pathlib import Path
import re
import shutil


def sources(preparer: Path) -> list[Path]:
    found = sorted((preparer / 'tools/vulkan_scene').glob('*.py'), key=lambda path: path.name)
    if not any(path.name == 'campaign.py' for path in found):
        raise ValueError(f'campaign preparer missing in {preparer}')
    return found


def _text(path: Path) -> bytes:
    return path.read_bytes().replace(b'\r\n', b'\n')


def recipe(preparer: Path, xex_sha256: str) -> str:
    digest = hashlib.sha256(b'N3VKCAMP1\0')
    for path in sources(preparer):
        digest.update(path.name.encode() + b'\0' + _text(path))
    digest.update(xex_sha256.encode())
    return digest.hexdigest()


def supported_xex(guard_header: Path) -> str:
    found = re.findall(r'kSupportedXexSha256\s*=\s*"([0-9a-f]{64})"',
                       guard_header.read_text(encoding='utf-8'))
    if len(found) != 1:
        raise ValueError(f'no supported executable in {guard_header}')
    return found[0]


def write_header(path: Path, key: str) -> None:
    content = ('// Written by tools/campaign_recipe.py.\n#pragma once\n\n'
               'namespace n3::recomp {\n'
               f'inline constexpr char kCampaignRecipe[] =\n    "{key}";\n'
               '}  // namespace n3::recomp\n')
    # Unchanged, it must not compile the program again.
    if path.is_file() and path.read_text(encoding='utf-8') == content:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding='utf-8', newline='\n')


def install(preparer: Path, target: Path, key: str) -> None:
    """Leave exactly the files of the key. A bundled `python` folder stays."""
    if (target / 'tools').exists():
        shutil.rmtree(target / 'tools')
    package = target / 'tools/vulkan_scene'
    package.mkdir(parents=True)
    # Without it any `tools` package of the system's Python would come first.
    (target / 'tools/__init__.py').write_bytes(b'')
    for path in sources(preparer):
        (package / path.name).write_bytes(_text(path))
    (target / 'run.py').write_bytes(_text(preparer / 'run.py'))
    (target / 'recipe').write_text(key + '\n', encoding='ascii', newline='\n')


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('preparer', type=Path, help='folder with run.py and tools/vulkan_scene')
    parser.add_argument('guard', type=Path, help='xex_guard.h, which names the supported game')
    parser.add_argument('header', type=Path, help='C++ header to write')
    parser.add_argument('target', type=Path, help='`preparer` folder beside the program')
    args = parser.parse_args()
    key = recipe(args.preparer, supported_xex(args.guard))
    write_header(args.header, key)
    install(args.preparer, args.target, key)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

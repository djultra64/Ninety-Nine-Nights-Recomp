#!/usr/bin/env python3
"""Make the `game` folder of a built program a link to the prepared data:
a directory junction on Windows, which needs no special rights, and a symbolic
link elsewhere. Nothing is copied and nothing behind a link is ever removed."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import sys


def link_target(link: Path) -> str | None:
    """Where the link points, or None when `link` is not a link."""
    try:
        return os.readlink(link)
    except OSError:
        return None


def link_game_data(data: Path, link: Path) -> None:
    if not data.is_dir():
        raise OSError(f'the prepared game data is missing: {data}')
    # Resolved: the folder may itself be a link into prepared or imported data.
    parent = link.parent.resolve()
    for folder in (parent, *parent.parents):
        if (folder / 'default.xex').is_file():
            raise OSError(f'{link} is inside the game data in {folder}: build somewhere else')
    target = link_target(link)
    # A file, or a link that leads to one, is not ours to replace.
    if os.path.lexists(link) and not link.is_dir() and (target is None or link.exists()):
        raise OSError(f'{link} is not a folder: move it away and build again')
    if target is not None:
        if link.exists() and os.path.samefile(link, data):
            return
        # Removes the link itself and leaves what it points to.
        if os.name == 'nt':
            os.rmdir(link)
        else:
            os.unlink(link)
    elif os.path.lexists(link):
        # A real folder is the player's own game data.
        print(f'{link} is a real folder and is left as it is')
        return
    link.parent.mkdir(parents=True, exist_ok=True)
    if os.name == 'nt':
        import _winapi
        _winapi.CreateJunction(str(data.resolve()), str(link))
        # A junction cannot point to a network share.
        if not link.is_dir():
            os.rmdir(link)
            raise OSError(f'cannot link {link} to {data}: build on a local drive')
    else:
        os.symlink(data.resolve(), link, target_is_directory=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('data', type=Path, help='the prepared game data')
    parser.add_argument('link', type=Path, help='the `game` path in the data folder')
    args = parser.parse_args()
    try:
        link_game_data(args.data, args.link)
    except OSError as exc:
        print(f'game data link: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

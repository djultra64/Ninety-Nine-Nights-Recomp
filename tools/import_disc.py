#!/usr/bin/env python3
"""Import a verified N3 disc or extracted copy into a private game directory."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath, PureWindowsPath
import shutil
import stat
import subprocess
import sys
import tempfile
import zipfile

try:
    from .xex_identity import IdentityError, read_bounded, require_supported
except ImportError:
    from xex_identity import IdentityError, read_bounded, require_supported


class DiscImportError(RuntimeError):
    pass


def import_game_directory(source: Path, destination: Path, local_root: Path,
                          expected: dict) -> Path:
    """Copy a verified extracted game to a new private directory."""
    source = source.resolve()
    local_root = local_root.resolve()
    destination = destination.resolve()
    if not local_root.is_dir() or destination == local_root or not destination.is_relative_to(local_root):
        raise DiscImportError('destination must be a new directory inside local')
    if destination.exists():
        raise DiscImportError('destination already exists')
    if not source.is_dir() or destination.is_relative_to(source) or source.is_relative_to(destination):
        raise DiscImportError('source must be a separate directory')
    try:
        xex = source / 'default.xex'
        if not stat.S_ISREG(xex.lstat().st_mode):
            raise DiscImportError('game executable must be a regular file')
        require_supported(read_bounded(xex), expected)
        files = []
        directories = [Path('.')]
        total = 0
        def fail_walk(error):
            raise error
        for current, child_dirs, child_files in os.walk(source, followlinks=False, onerror=fail_walk):
            current_path = Path(current)
            for name in child_dirs + child_files:
                path = current_path / name
                relative = path.relative_to(source)
                mode = path.lstat().st_mode
                if relative == Path('.n3-import-incomplete'):
                    raise DiscImportError('source contains an incomplete import marker')
                if getattr(path, 'is_junction', lambda: False)():
                    raise DiscImportError('source contains a junction')
                if stat.S_ISDIR(mode):
                    directories.append(relative)
                elif stat.S_ISREG(mode):
                    files.append(relative)
                    total += path.stat().st_size
                else:
                    raise DiscImportError('source contains a symlink or unsupported file')
        if shutil.disk_usage(local_root).free < total + 128 * 1024 * 1024:
            raise DiscImportError('insufficient free space for game import')
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.mkdir(exist_ok=False)
        marker = destination / '.n3-import-incomplete'
        marker.write_text('Import in progress; do not use this directory until complete.\n',
                          encoding='utf-8')
        for relative in directories[1:]:
            (destination / relative).mkdir()
        for relative in files:
            flags = os.O_RDONLY | getattr(os, 'O_BINARY', 0) | getattr(os, 'O_NOFOLLOW', 0)
            with os.fdopen(os.open(source / relative, flags), 'rb') as original:
                before = os.fstat(original.fileno())
                if not stat.S_ISREG(before.st_mode):
                    raise DiscImportError('source changed during import')
                with (destination / relative).open('xb') as target:
                    shutil.copyfileobj(original, target, 8 * 1024 * 1024)
                    copied = target.tell()
                after = os.fstat(original.fileno())
                if (copied != before.st_size or before.st_size != after.st_size or
                        before.st_mtime_ns != after.st_mtime_ns or
                        before.st_ctime_ns != after.st_ctime_ns):
                    raise DiscImportError('source changed during import')
        require_supported(read_bounded(destination / 'default.xex'), expected)
        marker.unlink()
    except DiscImportError:
        raise
    except (OSError, ValueError, IdentityError) as exc:
        raise DiscImportError(f'game directory import failed: {exc}') from exc
    return destination


def _hash_stream(stream, expected_size: int, destination=None) -> str:
    digest = hashlib.sha256()
    total = 0
    while chunk := stream.read(8 * 1024 * 1024):
        total += len(chunk)
        if total > expected_size:
            raise DiscImportError('disc exceeds expected size')
        digest.update(chunk)
        if destination is not None:
            destination.write(chunk)
    if total != expected_size:
        raise DiscImportError('disc size does not match supported copy')
    return digest.hexdigest()


def _verify_iso(path: Path, expected: dict) -> None:
    size = expected.get('iso_size')
    digest = expected.get('iso_sha256')
    if not isinstance(size, int) or size <= 0 or not isinstance(digest, str):
        raise DiscImportError('invalid disc identity manifest')
    flags = os.O_RDONLY | getattr(os, 'O_NONBLOCK', 0) | getattr(os, 'O_BINARY', 0)
    with os.fdopen(os.open(path, flags), 'rb') as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size != size:
            raise DiscImportError('disc must be a regular file with the expected size')
        actual = _hash_stream(stream, size)
    if actual != digest:
        raise DiscImportError('unsupported disc SHA-256')


def _unpack_zip(path: Path, temporary: Path, expected: dict) -> Path:
    with zipfile.ZipFile(path) as archive:
        entries = archive.infolist()
        if len(entries) != 1:
            raise DiscImportError('ZIP must contain exactly one ISO file')
        info = entries[0]
        name = info.filename
        mode = info.external_attr >> 16
        if (info.is_dir() or stat.S_ISLNK(mode) or PurePosixPath(name).name != name
                or PureWindowsPath(name).name != name or name in ('.', '..')
                or not name.lower().endswith('.iso')):
            raise DiscImportError('ZIP contains an unsafe or unsupported entry')
        if info.file_size != expected.get('iso_size'):
            raise DiscImportError('ZIP disc size does not match supported copy')
        output = temporary / 'disc.iso'
        with archive.open(info) as source, output.open('xb') as target:
            actual = _hash_stream(source, info.file_size, target)
        # Reading ZipExtFile to the end verifies the archive CRC too.
        if actual != expected.get('iso_sha256'):
            raise DiscImportError('unsupported disc SHA-256')
        return output


def import_disc(disc: Path, destination: Path, local_root: Path, extractor: Path,
                expected: dict) -> Path:
    local_root = local_root.resolve()
    destination = destination.resolve()
    if not local_root.is_dir() or destination == local_root or not destination.is_relative_to(local_root):
        raise DiscImportError('destination must be a new directory inside local')
    if destination.exists():
        raise DiscImportError('destination already exists')
    if not extractor.is_file():
        raise DiscImportError('extract-xiso executable is missing')
    iso_size = expected.get('iso_size')
    if not isinstance(iso_size, int) or iso_size <= 0:
        raise DiscImportError('invalid disc identity manifest')
    # The known disc expands to less than its ISO size. A ZIP additionally
    # needs a private temporary ISO; leave a small margin for logs/metadata.
    needed = iso_size * (2 if disc.suffix.lower() == '.zip' else 1) + 128 * 1024 * 1024
    if shutil.disk_usage(local_root).free < needed:
        raise DiscImportError('insufficient free space for disc import')
    try:
        with tempfile.TemporaryDirectory(prefix='.n3-disc-', dir=local_root) as scratch:
            source = _unpack_zip(disc, Path(scratch), expected) if disc.suffix.lower() == '.zip' else disc
            _verify_iso(source, expected)
            destination.parent.mkdir(parents=True, exist_ok=True)
            destination.mkdir(exist_ok=False)
            marker = destination / '.n3-import-incomplete'
            marker.write_text('Import in progress; do not use this directory until complete.\n',
                              encoding='utf-8')
            with (destination / '.n3-import.log').open('wb') as log:
                subprocess.run([str(extractor), '-x', '-d', str(destination), str(source)],
                               stdout=log, stderr=subprocess.STDOUT, check=True)
            xex = destination / 'default.xex'
            if xex.resolve().parent != destination:
                raise DiscImportError('extracted executable is outside destination')
            require_supported(read_bounded(xex), expected)
            marker.unlink()
    except DiscImportError:
        raise
    except (OSError, ValueError, zipfile.BadZipFile, subprocess.CalledProcessError, IdentityError) as exc:
        raise DiscImportError(f'disc import failed: {exc}') from exc
    return destination


def main() -> int:
    repo = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument('--disc', type=Path, help='supported ISO or ZIP containing it')
    inputs.add_argument('--game-directory', type=Path, help='supported extracted game directory')
    parser.add_argument('--destination', type=Path, required=True, help='new directory below local')
    parser.add_argument('--extractor', type=Path, help='extract-xiso executable (required for disc)')
    args = parser.parse_args()
    if args.disc and not args.extractor:
        parser.error('--extractor is required with --disc')
    try:
        expected = json.loads((repo / 'config/supported-game.json').read_text(encoding='utf-8'))
        result = (import_disc(args.disc, args.destination, repo / 'local', args.extractor, expected)
                  if args.disc else import_game_directory(args.game_directory, args.destination,
                                                          repo / 'local', expected))
    except (OSError, ValueError, DiscImportError) as exc:
        print(f'import failed: {exc}', file=sys.stderr)
        return 1
    print(f'Imported game files into {result}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

#!/usr/bin/env python3
"""Tie an installed ReXGlue SDK to the pinned sources it was built from.

`write` runs once after `cmake --install`: it checks the source checkout against
config/rexglue-sdk.json (the pinned commit, its submodules and exactly the pinned
patches, each in the SDK or in the `submodule` it names) and records the hash of
every file in the install prefix. The bootstrap
refuses a prefix whose receipt is missing, names other sources, or no longer
matches the files.

The receipt is an integrity check from the moment it is written: it catches a
wrong, mixed or half installed SDK. It does not prove that the files were built
from the checkout, and it is not a defence against someone who can rewrite it.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

RECEIPT_NAME = 'n3-sdk-receipt.json'
REPO_ROOT = Path(__file__).resolve().parent.parent
PIN_PATH = REPO_ROOT / 'config/rexglue-sdk.json'

# The libraries the generated host links, which Windows links through import
# libraries, and the modules it loads at runtime.
_LINKED = ('rexapp', 'rexbase', 'rexppc', 'rexkernel', 'rexxam', 'rexxbdm')
_MODULES = ('rexfilesystem', 'rexui', 'rexui-sdl3', 'rexgpu', 'rexgpu-xenos-vulkan',
            'rexgpu-xenos-null', 'rexapu', 'rexapu-sdl3', 'rexhid', 'rexhid-sdl3')
_WINDOWS_MODULES = ('rexgpu-xenos-d3d12', 'rexhid-xinput')
_HEADERS = ('include/rex/version.h', 'include/rex/app/title_app.h', 'include/SDL3/SDL.h')
# The tool writes its log beside itself.
_LOG_FOLDER = 'bin/logs/'


class ReceiptError(RuntimeError):
    pass


def package_dir(sdk_root: Path, config: str) -> str:
    """The folder below the prefix that holds a CMake package, wherever the libraries go."""
    found = sorted(sdk_root.rglob(config))
    if len(found) != 1:
        raise ReceiptError(f'SDK install at {sdk_root} needs one {config}, found {len(found)}')
    return found[0].parent.relative_to(sdk_root).as_posix()


def required_files(sdk_root: Path, platform: str) -> list[str]:
    """Paths below the install prefix that a host of this platform cannot do without."""
    rexglue = package_dir(sdk_root, 'rexglueConfig.cmake')
    sdl = package_dir(sdk_root, 'SDL3Config.cmake')
    # <libdir>/cmake/rexglue: lib, lib64 or a multiarch folder.
    libdir = Path(rexglue).parent.parent.as_posix()
    package = [f'{rexglue}/rexglueConfig.cmake', f'{rexglue}/rexglueConfigVersion.cmake',
               f'{sdl}/SDL3Config.cmake', *_HEADERS]
    if platform == 'win32':
        modules = (*_LINKED, *_MODULES, *_WINDOWS_MODULES, 'SDL3')
        return ['bin/rexglue.exe', *(f'bin/{name}.dll' for name in modules),
                *(f'{libdir}/{name}.lib' for name in (*_LINKED, 'SDL3')), *package]
    return ['bin/rexglue', *(f'{libdir}/lib{name}.so' for name in (*_LINKED, *_MODULES)),
            f'{libdir}/libSDL3.so.0', *package]


def _installed_files(sdk_root: Path) -> list[str]:
    files = (path.relative_to(sdk_root).as_posix() for path in sdk_root.rglob('*')
             if path.is_file())
    return sorted(name for name in files
                  if name != RECEIPT_NAME and not name.startswith(_LOG_FOLDER))


def _sha256(path: Path) -> str:
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def _git(source: Path, *args: str, index: Path | None = None) -> str:
    env = None if index is None else {**os.environ, 'GIT_INDEX_FILE': str(index)}
    try:
        return subprocess.run(['git', '-C', str(source), *args], check=True, text=True,
                              capture_output=True, env=env).stdout
    except (OSError, subprocess.CalledProcessError) as exc:
        raise ReceiptError(f'cannot read the SDK sources at {source}: {exc}') from exc


def _require_sources(source: Path, patches: list[dict], submodules: dict[str, str],
                     repo_root: Path) -> None:
    """Every working tree must be its commit with exactly the patches pinned for it."""
    by_tree: dict[str, list[dict]] = {'': []}
    for patch in patches:
        path = repo_root / patch['path']
        if not path.is_file() or _sha256(path) != patch['sha256']:
            raise ReceiptError(f'{path} is not the patch the SDK pin records')
        name = patch.get('submodule', '')
        if name and name not in submodules:
            raise ReceiptError(f'{patch["path"]} is for {name}, which the SDK pin does not list')
        by_tree.setdefault(name, []).append(patch)
    # The SDK sees a patched submodule as changed; that submodule is checked by itself.
    for name, pinned in by_tree.items():
        _require_tree(source / name, name, pinned, repo_root,
                      set() if name else set(by_tree) - {''})


def _require_tree(source: Path, name: str, patches: list[dict], repo_root: Path,
                  checked_apart: set[str]) -> None:
    where = f'SDK sources in {name}' if name else 'SDK sources'
    with tempfile.TemporaryDirectory() as temp:
        expected_index, actual_index = Path(temp) / 'expected', Path(temp) / 'actual'
        _git(source, 'read-tree', 'HEAD', index=expected_index)
        for patch in patches:
            _git(source, 'apply', '--cached', str((repo_root / patch['path']).resolve()),
                 index=expected_index)
        expected = _git(source, 'write-tree', index=expected_index).strip()
        patched = set(_git(source, 'diff-tree', '-r', '--name-only', 'HEAD', expected).splitlines())
        # Also what `add` cannot see: a submodule with changes of its own.
        status = _git(source, 'status', '--porcelain', '--no-renames', '--untracked-files=all',
                      '--ignore-submodules=none').splitlines()
        stray = [line for line in status if line[3:] not in patched
                 # Unstaged only: a staged submodule commit is a change of the SDK itself.
                 and not (line[0] == ' ' and line[3:] in checked_apart)]
        if stray:
            raise ReceiptError(f'{where} are modified:\n' + '\n'.join(stray))
        _git(source, 'read-tree', 'HEAD', index=actual_index)
        _git(source, 'add', '--all', index=actual_index)
        if _git(source, 'write-tree', index=actual_index).strip() != expected:
            raise ReceiptError(f'{where} do not match the pinned patches: '
                               + (', '.join(patch['path'] for patch in patches) or 'none'))


def source_state(source: Path, pin: dict,
                 repo_root: Path = REPO_ROOT) -> tuple[str, dict[str, str], str]:
    """The commit, submodules and `git submodule status` of a checkout that matches the pin."""
    commit = _git(source, 'rev-parse', 'HEAD').strip()
    if commit != pin['commit']:
        raise ReceiptError(f'SDK sources are at commit {commit}, not {pin["commit"]}')
    submodules = {}
    status = _git(source, 'submodule', 'status', '--recursive')
    for line in status.splitlines():
        # A leading '-', '+' or 'U' marks a submodule that is not the recorded one.
        if line[0] != ' ':
            raise ReceiptError(f'SDK submodules are not at the recorded commits: {line.strip()}')
        sha, path = line.split()[:2]
        submodules[path] = sha
    if submodules != pin['submodules']:
        differing = sorted(set(submodules.items()) ^ set(pin['submodules'].items()))
        raise ReceiptError(f'SDK submodules differ from the pinned list: {differing}')
    _require_sources(source, pin.get('patches', []), submodules, repo_root)
    return commit, submodules, status


def write_receipt(sdk_root: Path, pin: dict, commit: str, submodules: dict[str, str],
                  submodule_status: str, platform: str) -> Path:
    files = _installed_files(sdk_root)
    missing = sorted(set(required_files(sdk_root, platform)) - set(files))
    if missing:
        raise ReceiptError(f'SDK install is incomplete: {", ".join(missing)}')
    receipt = {'version': pin['version'], 'commit': commit, 'submodules': submodules,
               'submodule_status': submodule_status, 'patches': pin.get('patches', []),
               'platform': platform,
               'files': {name: _sha256(sdk_root / name) for name in files}}
    path = sdk_root / RECEIPT_NAME
    path.write_text(json.dumps(receipt, indent=2) + '\n', encoding='utf-8')
    return path


def verify_receipt(sdk_root: Path, pin: dict, platform: str,
                   pin_name: str = PIN_PATH.name) -> None:
    path = sdk_root / RECEIPT_NAME
    try:
        receipt = json.loads(path.read_text(encoding='utf-8'))
    except (OSError, ValueError) as exc:
        raise ReceiptError(f'no readable SDK receipt at {path}: {exc}. '
                           'Write it with tools/sdk_receipt.py after installing the SDK.') from exc
    if not isinstance(receipt, dict):
        raise ReceiptError(f'SDK receipt {path} is not a JSON object')
    for key in ('version', 'commit', 'submodules', 'patches'):
        if receipt.get(key) != pin.get(key, []):
            raise ReceiptError(f'SDK receipt {path} names another {key} than {pin_name}')
    files = receipt.get('files')
    if (receipt.get('platform') != platform or not isinstance(files, dict)
            or not isinstance(receipt.get('submodule_status'), str)):
        raise ReceiptError(f'SDK receipt {path} is not one of this platform and tool')
    # The whole prefix: CMake reads headers, import libraries and package files too.
    for name in sorted(set(files) | set(_installed_files(sdk_root))):
        installed = sdk_root / name
        if not installed.is_file() or files.get(name) != _sha256(installed):
            raise ReceiptError(f'{installed} is not the file the SDK receipt records')
    unrecorded = sorted(set(required_files(sdk_root, platform)) - set(files))
    if unrecorded:
        raise ReceiptError(f'SDK receipt {path} lacks {", ".join(unrecorded)}')


def load_pin(path: Path = PIN_PATH) -> dict:
    return json.loads(path.read_text(encoding='utf-8'))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('command', choices=('write', 'verify'))
    parser.add_argument('--sdk', type=Path, required=True, help='the install prefix')
    parser.add_argument('--source', type=Path, help='the SDK checkout it was built from (write)')
    parser.add_argument('--pin', type=Path, default=PIN_PATH,
                        help='the SDK pin (default: the one in this repository)')
    args = parser.parse_args()
    try:
        pin = load_pin(args.pin)
        sdk_root = args.sdk.resolve()
        if args.command == 'write':
            if args.source is None:
                parser.error('write needs --source')
            state = source_state(args.source.resolve(), pin)
            print(f'SDK receipt: {write_receipt(sdk_root, pin, *state, sys.platform)}')
        else:
            verify_receipt(sdk_root, pin, sys.platform, args.pin.name)
            print(f'SDK receipt matches {sdk_root}')
    except (OSError, ValueError, ReceiptError) as exc:
        print(f'sdk receipt: {exc}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

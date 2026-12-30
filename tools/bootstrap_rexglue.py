#!/usr/bin/env python3
"""Generate a private N3 ReXGlue project from the verified local game copy."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path, PurePath
import shutil
import subprocess
import sys

try:
    from .native_options_resource import stage_resolution_resources
    from .sdk_receipt import ReceiptError, load_pin, package_dir, verify_receipt
    from .xex_identity import IdentityError, read_bounded, require_supported
except ImportError:  # Executed as a script instead of a module.
    from native_options_resource import stage_resolution_resources
    from sdk_receipt import ReceiptError, load_pin, package_dir, verify_receipt
    from xex_identity import IdentityError, read_bounded, require_supported


class BootstrapError(RuntimeError):
    pass


def _run(args: list[str]) -> None:
    try:
        subprocess.run(args, check=True)
    except (OSError, subprocess.CalledProcessError) as exc:
        raise BootstrapError(f'command failed: {args[0]}: {exc}') from exc


def _check_cmake_path(path: PurePath) -> None:
    """Refuse a path that CMake would split or truncate."""
    if any(part in path.as_posix() for part in (';', '"', '\\', '$<', ']==]', '\n')):
        raise BootstrapError(f'CMake cannot carry this path; rename it: {path}')


def _require_sdk(sdk_root: Path, binary: Path, pin: dict) -> None:
    if not binary.is_file():
        raise BootstrapError(f'SDK binary missing: {binary}')
    # Hashes first: nothing from the prefix runs until it matches its receipt.
    try:
        verify_receipt(sdk_root, pin, sys.platform)
    except (OSError, ReceiptError) as exc:
        raise BootstrapError(str(exc)) from exc
    try:
        output = subprocess.run([str(binary), '--version'], check=True,
                                text=True, capture_output=True).stdout
    except (OSError, subprocess.CalledProcessError) as exc:
        raise BootstrapError(f'cannot check SDK version: {exc}') from exc
    version = output.strip().partition('\n')[0].strip()
    if version != pin['version']:
        raise BootstrapError(f'SDK {pin["version"]} required, found {version!r}')


def fps60_sdk_pin(repo_root: Path, *, vulkan_mission: bool = False) -> dict:
    """Both player builds use the complete, checked-in SDK pin."""
    pin = load_pin(repo_root / 'config/rexglue-sdk.json')
    return pin


def _require_vulkan_mission(fps60_sdk: bool) -> None:
    if not fps60_sdk:
        raise BootstrapError('--vulkan-mission requires --fps60-control --fps60-sdk')
    if not (sys.platform == 'win32' or sys.platform.startswith('linux')):
        raise BootstrapError('--vulkan-mission requires Linux or Windows')


def _mission_copies(repo_root: Path) -> dict[str, Path]:
    """Live campaign feed, renderer and preparer. Private prepared data stays local."""
    recomp, scene = repo_root / 'src/recomp', repo_root / 'src/render/vulkan_scene'
    paths = [*(recomp / 'fps60').glob('mission_*.h'), *(recomp / 'fps60').glob('movie_*'),
             *filter(Path.is_file, scene.rglob('*')),
             *recomp.glob('campaign_*'), *recomp.glob('scene_notice.*')]
    copies = {path.relative_to(repo_root).as_posix(): path for path in sorted(paths)}
    # The layout campaign_recipe.py puts beside the program.
    for path in sorted((repo_root / 'tools/vulkan_scene').glob('*.py')):
        copies[f'preparer/tools/vulkan_scene/{path.name}'] = path
    copies['preparer/run.py'] = repo_root / 'tools/campaign_run.py'
    copies['campaign_recipe.py'] = repo_root / 'tools/campaign_recipe.py'
    return copies


def _sdk_location(sdk_root: Path) -> str:
    """n3-sdk.cmake: where the project's find_package must look, and nowhere else."""
    paths = {'N3_SDK_PREFIX': sdk_root,
             'N3_SDK_REXGLUE_DIR': sdk_root / package_dir(sdk_root, 'rexglueConfig.cmake'),
             'N3_SDK_SDL3_DIR': sdk_root / package_dir(sdk_root, 'SDL3Config.cmake')}
    return ('# Written by the bootstrap: the SDK whose receipt it verified.\n'
            + ''.join(f'set({name} [==[{path.as_posix()}]==])\n' for name, path in paths.items()))


def _copies(repo_root: Path) -> dict[str, Path]:
    """What goes from the repository into the project, by destination."""
    recomp = repo_root / 'src/recomp'
    return {
        'verified-functions.toml': repo_root / 'config/recomp/verified-functions.toml',
        'CMakeLists.txt': repo_root / 'templates/rexglue-host/CMakeLists.txt',
        'src/main.cpp': repo_root / 'templates/rexglue-host/main.cpp',
        'n3_recomp.manifest': recomp / 'n3_recomp.manifest',
        'verify_game.cmake': repo_root / 'templates/rexglue-host/verify_game.cmake',
        # The build checks the SDK receipt again, against the pin of this run.
        'n3-sdk/sdk_receipt.py': repo_root / 'tools/sdk_receipt.py',
        'n3-sdk/rexglue-sdk.json': repo_root / 'config/rexglue-sdk.json',
        **{f'src/recomp/{name}': recomp / name
           for name in ('audio_callback_fpscr.cpp', 'audio_callback_hook.cpp',
                        'frame_rate_hooks.cpp', 'frame_rate_hooks.h', 'frame_rate_policy.h',
                        'game_language.cpp', 'game_language.h',
                        'native_option_event.cpp', 'native_option_event.h',
                        'player_paths.cpp', 'player_paths.h', 'xenos_player_app.h',
                        'xenos_sdl.h', 'xenos_video_options.cpp', 'xenos_video_options.h',
                        'xenos_video_options_hooks.cpp', 'xenos_video_options_hooks.h',
                        'xenos_window_size.cpp', 'xenos_window_size.h', 'xenos_write_guard.h',
                        'xex_guard.cpp', 'xex_guard.h')},
        **{f'src/settings/{name}': repo_root / 'src/settings' / name
           for name in ('display_trial.h', 'file_restart_journal.cpp', 'file_restart_journal.h',
                        'restart_resolution.h', 'resolution_profile_lock.cpp',
                        'resolution_profile_lock.h')},
        'src/sha256.cpp': repo_root / 'third_party/sha256/sha256.cpp',
        'src/sha256.h': repo_root / 'third_party/sha256/sha256.h',
        'SHA256_LICENSE': repo_root / 'third_party/sha256/LICENSE',
    }


def _discard(destination: Path, cause: BaseException) -> None:
    """Remove the workspace this run created, and say so if part of it stays."""
    shutil.rmtree(destination, ignore_errors=True)
    if not os.path.lexists(destination):
        return
    note = f'could not remove the unfinished project; delete {destination} before retrying'
    if isinstance(cause, BootstrapError):
        raise BootstrapError(f'{cause}; {note}') from cause
    print(note, file=sys.stderr)


def prepare_project(game_root: Path, sdk_root: Path, destination: Path,
                    local_root: Path, expected: dict[str, str], repo_root: Path, *,
                    xenos_video_options: bool = False, fps60_control: bool = False,
                    fps60_sdk: bool = False, vulkan_mission: bool = False) -> Path:
    """Verify first, then create a new private workspace and generate code.

    The expected identity is injectable for tests; the CLI only reads the
    repository's pinned manifest and never accepts an alternate one.
    """
    if fps60_sdk and not fps60_control:
        raise BootstrapError('--fps60-sdk requires --fps60-control')
    if vulkan_mission:
        _require_vulkan_mission(fps60_sdk)
    game_root = game_root.resolve()
    sdk_root = sdk_root.resolve()
    local_root = local_root.resolve()
    destination = destination.resolve()
    repo_root = repo_root.resolve()
    if xenos_video_options:
        if not (sys.platform == 'win32' or sys.platform.startswith('linux')):
            raise BootstrapError('Xenos video options require Linux or Windows')
        for path in (game_root, destination):
            _check_cmake_path(path)
    if destination == local_root or not destination.is_relative_to(local_root):
        raise BootstrapError('destination must be a subdirectory of local')
    if destination.is_relative_to(game_root):
        raise BootstrapError('destination must not be inside the game root')
    if destination.exists():
        raise BootstrapError('destination already exists; choose a new private directory')
    if (game_root / '.n3-import-incomplete').exists():
        raise BootstrapError('game import is incomplete')
    xex = game_root / 'default.xex'
    if not game_root.is_dir() or not xex.is_file() or xex.resolve().parent != game_root:
        raise BootstrapError('game root must contain a regular default.xex')
    # Codegen loads the executable through the SDK, which would apply the patch.
    if any(path.name.lower() == 'default.xexp' for path in game_root.iterdir()):
        raise BootstrapError('game root holds a default.xexp patch, which would change the '
                             'verified executable')
    try:
        require_supported(read_bounded(xex), expected)
    except (OSError, IdentityError) as exc:
        raise BootstrapError(f'unsupported game executable: {exc}') from exc

    binary = sdk_root / 'bin' / ('rexglue.exe' if os.name == 'nt' else 'rexglue')
    pin = (fps60_sdk_pin(repo_root, vulkan_mission=vulkan_mission) if fps60_sdk
           else load_pin(repo_root / 'config/rexglue-sdk.json'))
    _require_sdk(sdk_root, binary, pin)

    copies = _copies(repo_root)
    if fps60_control:
        copies |= {
            f'src/recomp/fps60/{name}': repo_root / 'src/recomp/fps60' / name
            for name in ('control.h', 'control.cpp', 'guest_hooks.cpp',
                         'mission_format.h', 'mission_sample.h', 'mission_feed.h',
                         'timeline.h', 'timeline.cpp', 'pose.h', 'pose.cpp',
                         'views.h', 'views.cpp', 'submission.h', 'submission.cpp')
        }
        if fps60_sdk:
            for name in ('actors.cpp', 'actors.h', 'scene.cpp', 'scene.h'):
                path = f'src/recomp/fps60/{name}'
                copies[path] = repo_root / path
    if vulkan_mission:
        copies |= _mission_copies(repo_root)
    if xenos_video_options:
        copies |= {
            'video-options.cmake': repo_root / 'templates/rexglue-host/video_options.cmake',
            'link_game_data.py': repo_root / 'tools/link_game_data.py',
        }
    if not all(path.is_file() for path in copies.values()):
        raise BootstrapError('verified configuration or host sources missing')
    try:
        destination.mkdir(parents=True, exist_ok=False)
    except OSError as exc:
        raise BootstrapError(f'cannot create private workspace: {exc}') from exc

    try:
        _generate_project(game_root, destination, binary, copies, expected,
                          _sdk_location(sdk_root), xenos_video_options, pin if fps60_sdk else None)
    except BaseException as exc:
        # mkdir refused an existing destination, so all of it comes from this run.
        # The video options copy the whole game: do not leave that behind.
        if xenos_video_options:
            _discard(destination, exc)
        raise
    return destination


def _generate_project(game_root: Path, destination: Path, binary: Path,
                      copies: dict[str, Path], expected: dict[str, str],
                      sdk_location: str, xenos_video_options: bool,
                      control_pin: dict | None = None) -> None:
    xex = game_root / 'default.xex'
    _run([str(binary), 'init', '--project-name', 'n3_recomp', '--xex-path', str(xex),
          '--game-root', str(game_root), '--project-root', str(destination), '--scan-dll'])
    manifest = destination / 'n3_recomp_manifest.toml'
    try:
        for name, source in copies.items():
            (destination / name).parent.mkdir(parents=True, exist_ok=True)
            if control_pin is not None and name == 'n3-sdk/rexglue-sdk.json':
                (destination / name).write_text(json.dumps(control_pin, indent=2) + '\n',
                                                encoding='utf-8')
            else:
                shutil.copyfile(source, destination / name)
        (destination / 'n3-sdk.cmake').write_text(sdk_location, encoding='utf-8')
        content = manifest.read_text(encoding='utf-8')
        if content.count('includes = []') != 1:
            raise BootstrapError('unexpected SDK template: manifest includes')
        manifest.write_text(content.replace('includes = []', 'includes = ["verified-functions.toml"]'),
                            encoding='utf-8')
        if xenos_video_options:
            try:
                stage_resolution_resources(game_root, destination / 'game-with-video-options')
            except (OSError, ValueError) as exc:
                raise BootstrapError(f'cannot stage Xenos video options: {exc}') from exc
        # Check once more immediately before applying revision-specific offsets.
        require_supported(read_bounded(xex), expected)
    except (OSError, ValueError, IdentityError) as exc:
        raise BootstrapError(f'cannot prepare project: {exc}') from exc
    _run([str(binary), 'codegen', str(manifest)])


def configure_command(destination: Path, sdk: Path, compiler: Path | None,
                      xenos_video_options: bool = False, fps60_control: bool = False,
                      fps60_sdk: bool = False, vulkan_mission: bool = False) -> list[str]:
    if fps60_sdk and not fps60_control:
        raise BootstrapError('--fps60-sdk requires --fps60-control')
    if vulkan_mission:
        _require_vulkan_mission(fps60_sdk)
    command = ['cmake', '-S', str(destination), '-B', str(destination / 'out/build'),
               '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
               f'-DCMAKE_PREFIX_PATH={sdk.resolve()}',
               '-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF']
    if fps60_control:
        command.append('-DN3_FPS60_CONTROL=ON')
    if fps60_sdk:
        command.append('-DN3_FPS60_SDK=ON')
    if vulkan_mission:
        command.append('-DN3_VULKAN_MISSION_LIVE=ON')
    if compiler:
        # The clang++ symlink name selects C++ driver/link behavior. Resolving
        # it to clang-21 silently omits libstdc++ from the link command.
        command.append(f'-DCMAKE_CXX_COMPILER={compiler.absolute()}')
    # The build checks the SDK and links the game data with scripts; use this
    # same Python.
    command.append(f'-DPython3_EXECUTABLE={Path(sys.executable).as_posix()}')
    return command


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--game-root', type=Path, required=True)
    parser.add_argument('--sdk', type=Path, required=True)
    parser.add_argument('--destination', type=Path, required=True)
    parser.add_argument('--xenos-video-options', action='store_true',
                        help='add the language row and the Video page to the original '
                             'options (Windows copies the game into the private project)')
    parser.add_argument('--fps60-control', action='store_true',
                        help='stage the private observation hooks and enable them with --build')
    parser.add_argument('--fps60-sdk', action='store_true',
                        help='require the frame control SDK and --fps60-control')
    parser.add_argument('--vulkan-mission', action='store_true',
                        help='draw campaign scenes with Vulkan; requires '
                             '--fps60-control --fps60-sdk and the ten-patch SDK')
    parser.add_argument('--build', action='store_true', help='also configure and build with CMake')
    parser.add_argument('--compiler', type=Path, help='Clang C++ compiler (default: CMake discovery)')
    parser.add_argument('--jobs', type=int, default=2)
    args = parser.parse_args()
    # The release SDK always includes both graphics patches. Older CLI
    # invocations without feature flags should build the same player.
    if not (args.fps60_control or args.fps60_sdk or args.vulkan_mission):
        args.fps60_control = args.fps60_sdk = args.vulkan_mission = True
    if args.fps60_sdk and not args.fps60_control:
        parser.error('--fps60-sdk requires --fps60-control')
    if args.vulkan_mission and not args.fps60_sdk:
        parser.error('--vulkan-mission requires --fps60-control --fps60-sdk')
    if args.jobs < 1 or args.jobs > 32:
        parser.error('--jobs must be between 1 and 32')
    try:
        expected = json.loads((repo_root / 'config/supported-game.json').read_text(encoding='utf-8'))
        destination = prepare_project(args.game_root, args.sdk, args.destination,
                                      repo_root / 'local', expected, repo_root,
                                      xenos_video_options=args.xenos_video_options,
                                      fps60_control=args.fps60_control, fps60_sdk=args.fps60_sdk,
                                      vulkan_mission=args.vulkan_mission)
        if args.build:
            try:
                _run(configure_command(destination, args.sdk, args.compiler,
                                       args.xenos_video_options, args.fps60_control, args.fps60_sdk,
                                       args.vulkan_mission))
                _run(['cmake', '--build', str(destination / 'out/build'),
                      '--parallel', str(args.jobs)])
            except BootstrapError as exc:
                raise BootstrapError(f'{exc}; the generated project is kept at {destination}, '
                                     'so fix the cause and build it with CMake') from exc
    except (OSError, ValueError, BootstrapError) as exc:
        print(f'bootstrap failed: {exc}', file=sys.stderr)
        return 1
    print(f'Private ReXGlue project: {destination}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())

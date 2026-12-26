import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
import unittest
from unittest import mock

from tools import bootstrap_rexglue as bootstrap
from tools import sdk_receipt
from tools import ui_resource as ui
from tools.bootstrap_rexglue import BootstrapError, prepare_project, configure_command
from tools.xex_identity import inspect_xex
from tests.test_native_options_resource import fixture as menu_fixture

REPO = Path(__file__).resolve().parent.parent
PIN = json.loads((REPO / 'config/rexglue-sdk.json').read_text(encoding='utf-8'))

# What `rexglue init` 0.15.0 writes that the bootstrap relies on.
SDK_STUB = '''#!/usr/bin/env python3
import os,pathlib,sys
if sys.argv[1:] == ['--version']:
    print('0.15.0'); print('Licensed under GPL-2.0-or-later'); sys.exit(0)
if sys.argv[1] == 'init':
    root = pathlib.Path(sys.argv[sys.argv.index('--project-root')+1]); (root / 'src').mkdir(parents=True)
    xex = os.path.relpath(sys.argv[sys.argv.index('--xex-path')+1], root).replace(os.sep, '/')
    (root / 'n3_recomp_manifest.toml').write_text('[project]\\nname="n3_recomp"\\nhook_sources = ["src"]\\n[entrypoint]\\nfile_path = "' + xex + '"\\nincludes = []\\n')
    (root / 'CMakeLists.txt').write_text('# written by init\\n')
    (root / 'src/main.cpp').write_text('// written by init\\n')
elif sys.argv[1] == 'codegen':
    (pathlib.Path(sys.argv[2]).parent / 'generated-ok').write_text('ok')
else: sys.exit(3)
'''


def fake_xex():
    data = bytearray(80)
    data[:4] = b'XEX2'
    struct.pack_into('>I', data, 20, 1)
    struct.pack_into('>II', data, 24, 0x00040006, 32)
    struct.pack_into('>IIII', data, 32, 0x5D48689C, 3, 3, 0x4D5307DB)
    return bytes(data)


# A stand-in for the SDK's CMake package: a codegen step that reruns when the XEX
# changes, as rexglue_add_codegen does, and nothing that needs the real SDK.
FAKE_PACKAGE = '''get_filename_component(_prefix "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
message(STATUS "fake rexglue from ${_prefix}")
include(CMakeFindDependencyMacro)
list(PREPEND CMAKE_PREFIX_PATH "${_prefix}")
find_dependency(SDL3 CONFIG)
macro(rexglue_project name)
  set(_stamp "${CMAKE_CURRENT_BINARY_DIR}/codegen.stamp")
  add_custom_command(OUTPUT "${_stamp}" COMMAND "${CMAKE_COMMAND}" -E touch "${_stamp}"
                     DEPENDS "${N3_FAKE_XEX}" VERBATIM)
  add_custom_target(${name}_codegen DEPENDS "${_stamp}")
endmacro()
macro(rexglue_setup_host_library target)
endmacro()
macro(rexglue_setup_target target)
  # The run path the SDK's helper gives a host.
  set_target_properties(${target} PROPERTIES INSTALL_RPATH "$ORIGIN;$ORIGIN/../lib64"
                        BUILD_WITH_INSTALL_RPATH ON)
  file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/host-sources.txt"
       CONTENT "$<TARGET_PROPERTY:${target},SOURCES>")
endmacro()
'''
FAKE_VERSION = '''set(PACKAGE_VERSION "0.15.0")
set(PACKAGE_VERSION_COMPATIBLE TRUE)
set(PACKAGE_VERSION_EXACT TRUE)
'''
FAKE_PACKAGE_FILES = {
    'cmake/rexglue/rexglueConfig.cmake': FAKE_PACKAGE,
    'cmake/rexglue/rexglueConfigVersion.cmake': FAKE_VERSION,
    'cmake/SDL3/SDL3Config.cmake': ('message(STATUS "fake SDL3 from ${CMAKE_CURRENT_LIST_DIR}")\n'
                                    'if(NOT TARGET SDL3::SDL3)\n'
                                    '  add_library(SDL3::SDL3 INTERFACE IMPORTED)\n'
                                    'endif()\n'),
}


# The install prefix, spelled out here rather than taken from the tool's own list.
LINKED = ('rexapp', 'rexbase', 'rexppc', 'rexkernel', 'rexxam', 'rexxbdm')
MODULES = ('rexfilesystem', 'rexui', 'rexui-sdl3', 'rexgpu', 'rexgpu-xenos-vulkan',
           'rexgpu-xenos-null', 'rexapu', 'rexapu-sdl3', 'rexhid', 'rexhid-sdl3')
WINDOWS_MODULES = ('rexgpu-xenos-d3d12', 'rexhid-xinput')


def sdk_tree(platform=sys.platform, libdir='lib64'):
    if platform == 'win32':
        binaries = ['bin/rexglue.exe',
                    *(f'bin/{name}.dll' for name in (*LINKED, *MODULES, *WINDOWS_MODULES, 'SDL3')),
                    *(f'{libdir}/{name}.lib' for name in (*LINKED, 'SDL3'))]
    else:
        binaries = ['bin/rexglue', *(f'{libdir}/lib{name}.so' for name in (*LINKED, *MODULES)),
                    f'{libdir}/libSDL3.so.0']
    return [*binaries,
            *(f'{libdir}/{name}' for name in FAKE_PACKAGE_FILES),
            f'{libdir}/cmake/rexglue/rexglueTargets.cmake',
            'include/rex/version.h', 'include/rex/app/title_app.h', 'include/rex/memory.h',
            'include/SDL3/SDL.h']


def install_fake_sdk(sdk, platform=sys.platform, libdir='lib64', receipt=True):
    """A complete install prefix and, unless told otherwise, its receipt."""
    for name in sdk_tree(platform, libdir):
        path = sdk / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b'file ' + name.encode())
    for name, content in FAKE_PACKAGE_FILES.items():
        (sdk / libdir / name).write_text(content, encoding='utf-8')
    binary = sdk / 'bin' / ('rexglue.exe' if platform == 'win32' else 'rexglue')
    binary.write_text(SDK_STUB, encoding='utf-8')
    binary.chmod(0o755)
    if receipt:
        write_fake_receipt(sdk, platform)


def write_fake_receipt(sdk, platform=sys.platform):
    sdk_receipt.write_receipt(sdk, PIN, PIN['commit'], dict(PIN['submodules']),
                              'literal status\n', platform)


class BootstrapReXGlueTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.game = self.root / 'game'
        self.game.mkdir()
        self.xex = self.game / 'default.xex'
        self.xex.write_bytes(fake_xex())
        self.expected = inspect_xex(fake_xex())
        self.sdk = self.root / 'sdk'
        install_fake_sdk(self.sdk)
        self.local = self.root / 'local'
        self.local.mkdir()
        self.dest = self.local / 'build'
        self.run_sdk_stub_with_python()

    def run_sdk_stub_with_python(self):
        """Windows cannot execute the shebang stub, so launch it with Python."""
        if os.name != 'nt':
            return
        run = subprocess.run
        binary = self.sdk / 'bin/rexglue.exe'

        def with_interpreter(args, **kwargs):
            if Path(args[0]) == binary:
                args = [sys.executable, *args]
            return run(args, **kwargs)

        patcher = mock.patch('tools.bootstrap_rexglue.subprocess.run', with_interpreter)
        patcher.start()
        self.addCleanup(patcher.stop)

    def prepare(self, game=None, destination=None):
        return prepare_project(game or self.game, self.sdk, destination or self.dest,
                               self.local, self.expected, REPO)

    def refused(self, pattern):
        with self.assertRaisesRegex(BootstrapError, pattern):
            self.prepare()
        self.assertFalse(self.dest.exists())

    def test_runtime_hash_matches_supported_game_manifest(self):
        expected = json.loads((REPO / 'config/supported-game.json').read_text())['sha256']
        self.assertIn(expected, (REPO / 'src/recomp/xex_guard.h').read_text())

    def test_generates_the_project_with_the_verified_boundaries_and_hooks(self):
        self.assertEqual(self.prepare(), self.dest)
        manifest = tomllib.loads((self.dest / 'n3_recomp_manifest.toml').read_text())
        self.assertEqual(manifest['entrypoint']['includes'], ['verified-functions.toml'])
        hints = tomllib.loads((self.dest / 'verified-functions.toml').read_text())
        self.assertEqual(set(hints['functions']),
                         {'0x8253F950', '0x82588FF8', '0x8253ED08', '0x8215B150'})
        self.assertEqual({hook['name'] for hook in hints['midasm_hook']},
                         {'N3ObserveFrameClock', 'N3SkipFrameWait', 'N3SleepBeforeDeadline',
                          'N3SelectPresentInterval'})
        self.assertTrue((self.dest / 'SHA256_LICENSE').is_file())
        self.assertTrue((self.dest / 'generated-ok').is_file())

    def test_the_host_is_a_title_app_with_a_backend_per_platform(self):
        self.prepare()
        app = (self.dest / 'src/main.cpp').read_text(encoding='utf-8')
        self.assertIn('#include <rex/app/title_app.h>', app)
        self.assertIn('#include "generated/default/n3_recomp_init.h"', app)
        # The player's start-up over the SDK's title app.
        self.assertIn('public n3::recomp::XenosPlayerApp<rex::app::TitleApp>', app)
        self.assertIn('XenosPlayerApp("n3_recomp", GetRecompiledModule())', app)
        self.assertIn('REX_TITLE_APP(N3RecompApp)', app)
        # One source for both platforms, each with its own backend.
        self.assertIn('"gpu.driver", "d3d12"', app)
        self.assertIn('"gpu.driver", "vulkan"', app)

    def test_every_host_source_is_copied_and_built_as_objects(self):
        self.prepare()
        cmake = (self.dest / 'CMakeLists.txt').read_text(encoding='utf-8')
        self.assertIn('find_package(rexglue 0.15.0 EXACT REQUIRED CONFIG', cmake)
        self.assertIn('rexglue_project(n3_recomp OUTPUT_DIR generated/default)', cmake)
        # An archive would drop the strong symbols that replace guest functions.
        self.assertIn('add_library(n3_recomp_common OBJECT', cmake)
        self.assertIn('rexglue_setup_host_library(n3_recomp_common)', cmake)
        self.assertIn('rexglue_setup_target(n3_recomp)', cmake)
        self.assertNotIn('rex::runtime', cmake)
        listed = re.findall(r'\bsrc/(?:\w+/)?\w+\.cpp\b', cmake)
        self.assertGreaterEqual(set(listed), {
            'src/main.cpp', 'src/sha256.cpp',
            *(f'src/recomp/{name}.cpp' for name in
              ('audio_callback_fpscr', 'audio_callback_hook', 'frame_rate_hooks',
               'player_paths', 'xex_guard'))})
        # Every copied source is built.
        copied = {path.relative_to(self.dest).as_posix()
                  for path in (self.dest / 'src').rglob('*.cpp')}
        self.assertEqual(copied, set(listed))
        for source in listed:
            self.assertTrue((self.dest / source).is_file(), source)
            for header in re.findall(r'^#include "(?!generated/)([^"]+)"',
                                     (self.dest / source).read_text(encoding='utf-8'),
                                     re.MULTILINE):
                self.assertTrue(any((self.dest / folder / header).is_file()
                                    for folder in ('src', 'src/recomp')), f'{source}: {header}')

    def test_the_host_checks_the_map_for_every_hooked_function(self):
        self.prepare()
        sources = ''.join(path.read_text(encoding='utf-8')
                          for path in (self.dest / 'src').rglob('*.cpp') if path.name != 'main.cpp')
        # Definitions replace a guest function; declarations only call one.
        hooked = set(re.findall(r'^extern "C" void sub_([0-9A-F]{8})\([^;{]*\{', sources,
                                re.MULTILINE))
        app = (self.dest / 'src/main.cpp').read_text(encoding='utf-8')
        self.assertEqual(set(re.findall(r'\{0x([0-9A-F]{8}), __imp__sub_\1\}', app)), hooked)
        self.assertEqual(len(hooked), 5)

    def test_the_bridges_take_guest_functions_from_the_generated_declarations(self):
        # A declaration of their own would still link after the generated
        # signature changed.
        self.prepare()
        for path in (self.dest / 'src').rglob('*.cpp'):
            source = path.read_text(encoding='utf-8')
            if path.name == 'main.cpp' or not re.search(r'\b(?:__imp__)?sub_[0-9A-F]{8}\b', source):
                continue
            self.assertIn('#include "generated/default/n3_recomp_init.h"', source, path.name)
            self.assertNotRegex(source, r'(?m)^extern "C" void (?:__imp__)?sub_[0-9A-F]{8}\([^{]*;',
                                path.name)

    def test_the_host_uses_no_removed_sdk_interface(self):
        self.prepare()
        removed = ('REXCVAR_', 'rex/runtime.h', 'rex/rex_app.h', 'rex/system/',
                   'rex/chrono/clock.h', 'rex::Runtime', 'restoreGuestBits', 'GuestMask)',
                   'FPSCRPlatform::ExceptionMask', 'guest_tick_frequency')
        for source in filter(Path.is_file, (self.dest / 'src').rglob('*')):
            text = source.read_text(encoding='utf-8')
            for name in removed:
                if name == 'GuestMask)':
                    self.assertNotRegex(text, r'\bRegister::GuestMask\b', source.name)
                else:
                    self.assertNotIn(name, text, source.name)

    def test_rejects_incomplete_import_before_preparing_project(self):
        (self.game / '.n3-import-incomplete').write_text('unfinished')
        self.refused('incomplete')

    def test_rejects_changed_xex_before_creating_workspace(self):
        self.xex.write_bytes(fake_xex() + b'changed')
        self.refused('unsupported')

    def test_rejects_existing_or_outside_local_destination(self):
        self.dest.mkdir()
        (self.dest / 'keep.txt').write_text('existing')
        with self.assertRaisesRegex(BootstrapError, 'already exists'):
            self.prepare()
        self.assertEqual((self.dest / 'keep.txt').read_text(), 'existing')
        with self.assertRaisesRegex(BootstrapError, 'local'):
            self.prepare(destination=self.root / 'outside')
        self.assertFalse((self.root / 'outside').exists())

    def test_rejects_a_destination_inside_the_game_before_creating_it(self):
        game = self.local / 'game'
        game.mkdir()
        (game / 'default.xex').write_bytes(fake_xex())
        with self.assertRaisesRegex(BootstrapError, 'inside the game'):
            self.prepare(game=game, destination=game / 'host/build')
        self.assertEqual([path.name for path in game.iterdir()], ['default.xex'])

    def test_rejects_the_sdk_of_the_release_candidate(self):
        binary = self.sdk / 'bin' / ('rexglue.exe' if os.name == 'nt' else 'rexglue')
        binary.write_text(SDK_STUB.replace("print('0.15.0')", "print('0.10.0')"), encoding='utf-8')
        write_fake_receipt(self.sdk)
        self.refused('SDK 0.15.0 required')

    def test_rejects_an_sdk_without_a_receipt(self):
        (self.sdk / sdk_receipt.RECEIPT_NAME).unlink()
        self.refused('receipt')

    def test_rejects_an_sdk_built_without_the_pinned_patch(self):
        receipt = self.sdk / sdk_receipt.RECEIPT_NAME
        content = json.loads(receipt.read_text(encoding='utf-8'))
        content['patches'] = []
        receipt.write_text(json.dumps(content), encoding='utf-8')
        with self.assertRaisesRegex(BootstrapError, 'patches'):
            self.prepare()

    def test_rejects_an_sdk_built_from_other_sources(self):
        receipt = self.sdk / sdk_receipt.RECEIPT_NAME
        for name, change in (
                ('commit', lambda data: data.update(commit='0' * 40)),
                ('submodule', lambda data: data['submodules'].update(
                    {'thirdparty/sdl3': '0' * 40})),
                ('missing submodule', lambda data: data['submodules'].pop('thirdparty/sdl3'))):
            with self.subTest(name):
                original = receipt.read_text(encoding='utf-8')
                data = json.loads(original)
                change(data)
                receipt.write_text(json.dumps(data), encoding='utf-8')
                self.refused('receipt')
                receipt.write_text(original, encoding='utf-8')

    def test_runs_nothing_from_an_sdk_that_does_not_match_its_receipt(self):
        marker = self.root / 'ran'
        binary = self.sdk / 'bin' / ('rexglue.exe' if os.name == 'nt' else 'rexglue')
        binary.write_text(SDK_STUB.replace(
            'if sys.argv', f'pathlib.Path({str(marker)!r}).touch()\nif sys.argv', 1),
            encoding='utf-8')
        self.refused('receipt records')
        self.assertFalse(marker.exists())

    def test_rejects_any_change_to_the_installed_prefix(self):
        for name in ('include/rex/memory.h', 'include/SDL3/SDL.h',
                     'lib64/cmake/rexglue/rexglueConfig.cmake',
                     'lib64/cmake/rexglue/rexglueTargets.cmake'):
            path = self.sdk / name
            original = path.read_bytes()
            with self.subTest(name=name, change='replaced'):
                path.write_bytes(original + b'other')
                self.refused(re.escape(Path(name).name))
            with self.subTest(name=name, change='missing'):
                path.unlink()
                self.refused(re.escape(Path(name).name))
            path.write_bytes(original)
        added = self.sdk / 'lib64/cmake/rexglue/added.cmake'
        added.write_text('set(x y)')
        self.refused('added.cmake')
        added.unlink()
        # The tool writes its log beside itself.
        (self.sdk / 'bin/logs').mkdir()
        (self.sdk / 'bin/logs/rexglue_001.log').write_text('log')
        self.prepare()

    def test_rejects_a_module_of_another_build(self):
        for name in sdk_tree():
            if 'gpu-xenos-' not in name:
                continue
            path = self.sdk / name
            original = path.read_bytes()
            with self.subTest(name=name, change='replaced'):
                path.write_bytes(original + b'other')
                self.refused(re.escape(Path(name).name))
            with self.subTest(name=name, change='missing'):
                path.unlink()
                self.refused(re.escape(Path(name).name))
            path.write_bytes(original)
        self.prepare()

    def test_rejects_a_patch_that_codegen_would_apply(self):
        (self.game / 'DEFAULT.XexP').write_bytes(b'patch')
        self.refused('default.xexp')

    def write_menu_resources(self):
        (self.game / 'data/Menu').mkdir(parents=True)
        (self.game / 'data/Menu/uioption.uitb').write_bytes(ui.encode(menu_fixture()))
        for lang in ('ENG', 'FRA', 'GER', 'ITA', 'SPA'):
            table = self.game / 'data/Text' / lang / f'defaulttexttable0000_{lang.lower()}.txt'
            table.parent.mkdir(parents=True)
            table.write_bytes(b'1 "Original"\r\n')

    def prepare_with_video_options(self, game=None, destination=None):
        return prepare_project(game or self.game, self.sdk, destination or self.dest,
                               self.local, self.expected, REPO, xenos_video_options=True)

    def test_video_options_require_the_local_menu_resource(self):
        with self.assertRaisesRegex(BootstrapError, 'uioption.uitb'):
            self.prepare_with_video_options()
        self.assertFalse(self.dest.exists())

    def test_video_options_project_stages_the_menu_and_links_it_beside_the_program(self):
        self.write_menu_resources()
        self.prepare_with_video_options()
        menu = (self.dest / 'game-with-video-options/data/Menu/uioption.uitb').read_bytes()
        names = [token.value for token in ui.decode(menu).tokens]
        self.assertIn(b'BT_OptionAntiAliasing', names)
        self.assertIn(b'BT_OptionDisplayMode', names)
        cmake = (self.dest / 'video-options.cmake').read_text(encoding='utf-8')
        self.assertIn('CMAKE_SYSTEM_NAME MATCHES "^(Linux|Windows)$"', cmake)
        # No path of this computer is compiled into the player's program.
        self.assertNotIn(self.game.resolve().as_posix(), cmake)
        self.assertIn('include("${CMAKE_CURRENT_SOURCE_DIR}/video-options.cmake" OPTIONAL)',
                      (self.dest / 'CMakeLists.txt').read_text(encoding='utf-8'))

    @unittest.skipUnless(shutil.which('cmake') and shutil.which('ninja'), 'needs CMake and Ninja')
    def test_the_build_links_the_staged_game_beside_the_program(self):
        self.write_menu_resources()
        self.configured_project(video_options=True)
        result = subprocess.run(['cmake', '--build', str(self.dest / 'out/build'), '--target',
                                 'n3_recomp_game'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        link = self.dest / 'out/build/recompdata/game'
        self.assertEqual(link.resolve(), (self.dest / 'game-with-video-options').resolve())

    def test_a_host_without_video_options_stages_and_links_nothing(self):
        self.write_menu_resources()
        self.prepare()
        for name in ('video-options.cmake', 'game-with-video-options', 'link_game_data.py'):
            self.assertFalse((self.dest / name).exists(), name)

    def test_the_player_host_builds_with_the_python_that_prepared_it(self):
        python = f'-DPython3_EXECUTABLE={Path(sys.executable).as_posix()}'
        for video_options in (False, True):
            self.assertIn(python, configure_command(self.dest, self.sdk, None,
                                                    xenos_video_options=video_options))

    def test_help_names_the_language_row_and_the_video_page(self):
        with mock.patch.object(sys, 'argv', ['bootstrap', '--help']), \
                mock.patch('sys.stdout', new_callable=io.StringIO) as output, \
                self.assertRaises(SystemExit):
            bootstrap.main()
        # argparse wraps lines, and may break at the hyphen.
        words = ''.join(output.getvalue().split())
        self.assertIn('thelanguagerowandtheVideopage', words)

    def test_failed_staging_leaves_the_destination_free_for_a_retry(self):
        self.write_menu_resources()
        keep = self.local / 'keep.txt'
        keep.write_text('before the run')
        table = self.game / 'data/Text/SPA/defaulttexttable0000_spa.txt'
        contents = table.read_bytes()
        table.unlink()
        with self.assertRaisesRegex(BootstrapError, 'cannot stage'):
            self.prepare_with_video_options()
        self.assertFalse(self.dest.exists())
        self.assertEqual(keep.read_text(), 'before the run')
        table.write_bytes(contents)
        self.prepare_with_video_options()
        self.assertTrue((self.dest / 'generated-ok').is_file())

    def test_interrupted_staging_leaves_no_project_behind(self):
        self.write_menu_resources()
        with mock.patch('tools.native_options_resource._add_unchanged',
                        side_effect=KeyboardInterrupt), \
                self.assertRaises(KeyboardInterrupt):
            self.prepare_with_video_options()
        self.assertFalse(self.dest.exists())
        self.assertTrue((self.game / 'default.xex').is_file())

    def test_a_failure_after_the_copy_leaves_no_project_behind(self):
        self.write_menu_resources()
        run = bootstrap._run

        def failing(command, error):
            def run_or_fail(args):
                if args[1] == command:
                    raise error
                run(args)
            return mock.patch.object(bootstrap, '_run', run_or_fail)

        failures = (('init', BootstrapError, BootstrapError('init failed')),
                    ('codegen', BootstrapError, BootstrapError('codegen failed')),
                    ('codegen', KeyboardInterrupt, KeyboardInterrupt()))
        for command, raised, error in failures:
            with self.subTest(command=command, raised=raised.__name__):
                with failing(command, error), self.assertRaises(raised):
                    self.prepare_with_video_options()
                self.assertFalse(self.dest.exists())
        self.prepare_with_video_options()
        self.assertTrue((self.dest / 'generated-ok').is_file())

    def test_leftovers_that_cannot_be_removed_are_reported(self):
        self.write_menu_resources()
        with mock.patch.object(bootstrap.shutil, 'rmtree'), \
                mock.patch.object(bootstrap, '_run',
                                  side_effect=BootstrapError('init failed')), \
                self.assertRaises(BootstrapError) as caught:
            self.prepare_with_video_options()
        self.assertIn('init failed', str(caught.exception))
        self.assertIn(f'delete {self.dest.resolve()}', str(caught.exception))

    def test_an_existing_destination_is_never_removed(self):
        self.write_menu_resources()
        self.dest.mkdir()
        (self.dest / 'keep.txt').write_text('existing')
        with self.assertRaisesRegex(BootstrapError, 'already exists'):
            self.prepare_with_video_options()
        self.assertEqual((self.dest / 'keep.txt').read_text(), 'existing')

    def test_video_options_reject_paths_cmake_would_split_or_truncate(self):
        self.write_menu_resources()
        for name in ('copy;two', 'copy]==]two'):
            odd = self.root / name
            odd.mkdir()
            (odd / 'default.xex').write_bytes(fake_xex())
            with self.subTest(game=name), self.assertRaisesRegex(BootstrapError, 'CMake'):
                self.prepare_with_video_options(game=odd)
            self.assertFalse(self.dest.exists())
            with self.subTest(destination=name), self.assertRaisesRegex(BootstrapError, 'CMake'):
                self.prepare_with_video_options(destination=self.local / name)
            self.assertFalse((self.local / name).exists())

    def test_every_character_cmake_cannot_carry_is_refused(self):
        # Most of these are legal in Linux names, and some in no Windows name.
        for part in (';', '"', '\\', '$<', ']==]', '\n'):
            with self.subTest(part=part), self.assertRaisesRegex(BootstrapError, 'CMake'):
                bootstrap._check_cmake_path(PurePosixPath(f'/home/n3/a{part}b'))
        bootstrap._check_cmake_path(PurePosixPath('/home/n3/N3 (copy) [a] $b'))

    def test_video_options_are_rejected_elsewhere_before_creating_anything(self):
        self.write_menu_resources()
        with mock.patch('tools.bootstrap_rexglue.sys.platform', 'darwin'), \
                self.assertRaisesRegex(BootstrapError, 'Linux or Windows'):
            self.prepare_with_video_options()
        self.assertFalse(self.dest.exists())

    def configured_project(self, extra=(), env=None, video_options=False):
        """A prepared project configured with real CMake and the stand-in package."""
        if video_options:
            self.prepare_with_video_options()
        else:
            self.prepare()
        header = self.dest / 'src/recomp/xex_guard.h'
        text = header.read_text(encoding='utf-8')
        pinned = json.loads((REPO / 'config/supported-game.json').read_text())['sha256']
        header.write_text(text.replace(pinned, hashlib.sha256(fake_xex()).hexdigest()),
                          encoding='utf-8')
        configure = configure_command(self.dest, self.sdk, None,
                                      xenos_video_options=video_options)
        result = subprocess.run([*configure, f'-DN3_FAKE_XEX={self.xex}', *extra],
                                capture_output=True, text=True,
                                env={**os.environ, **(env or {})})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    @unittest.skipUnless(sys.platform.startswith('linux') and shutil.which('cmake')
                         and shutil.which('ninja') and shutil.which('c++')
                         and shutil.which('readelf'), 'needs Linux, CMake, Ninja, C++ and binutils')
    def test_the_host_loads_the_sdl_beside_it_despite_a_library_path(self):
        # Steam puts folders with its own SDL3 in LD_LIBRARY_PATH; the SDK's carries
        # the recipe's two patches. The loader is only asked, the program never runs.
        def stub_sdl(path):
            path.parent.mkdir(exist_ok=True)
            subprocess.run(['c++', '-shared', '-fPIC', '-x', 'c++', os.devnull,
                            '-Wl,-soname,libSDL3.so.0', '-o', str(path)], check=True)

        library = self.sdk / 'lib64/libSDL3.so.0'
        stub_sdl(library)
        stub_sdl(self.root / 'other/libSDL3.so.0')
        (self.sdk / 'lib64/cmake/SDL3/SDL3Config.cmake').write_text(
            'add_library(SDL3::SDL3 SHARED IMPORTED)\n'
            'set_target_properties(SDL3::SDL3 PROPERTIES\n'
            f'  IMPORTED_LOCATION "{library.as_posix()}" IMPORTED_SONAME libSDL3.so.0)\n')
        write_fake_receipt(self.sdk)
        # A toolchain that drops unused libraries must still record SDL3.
        self.configured_project(extra=['-DCMAKE_EXE_LINKER_FLAGS=-Wl,--as-needed'])
        for source in self.dest.rglob('*.cpp'):
            source.write_text('')
        (self.dest / 'src/main.cpp').write_text('int main() {}\n')
        build = self.dest / 'out/build'
        result = subprocess.run(['cmake', '--build', str(build), '--target', 'n3_recomp'],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        shutil.copy(library, build)  # where the SDK stages it
        loaded = subprocess.run([str(build / 'n3_recomp')], capture_output=True, text=True,
                                env={**os.environ, 'LD_LIBRARY_PATH': str(self.root / 'other'),
                                     'LD_TRACE_LOADED_OBJECTS': '1'}).stdout
        self.assertIn(f'libSDL3.so.0 => {build / "libSDL3.so.0"} ', loaded)
        # DT_RPATH also outranks the system's folders: only the program's own.
        dynamic = subprocess.run(['readelf', '-d', str(build / 'n3_recomp')],
                                 capture_output=True, text=True, check=True).stdout
        self.assertIn('Library rpath: [$ORIGIN]\n', dynamic)

    def build_codegen(self):
        return subprocess.run(['cmake', '--build', str(self.dest / 'out/build'), '--target',
                               'n3_recomp_codegen'], capture_output=True, text=True)

    @unittest.skipUnless(os.name == 'nt' and shutil.which('cmake') and shutil.which('ninja'),
                         'needs Windows, CMake and Ninja')
    def test_the_plain_windows_host_gets_the_utf8_manifest(self):
        self.configured_project()
        sources = (self.dest / 'out/build/host-sources.txt').read_text(encoding='utf-8')
        self.assertIn('n3_recomp.manifest', sources.split(';'))
        self.assertIn('>UTF-8</activeCodePage>',
                      (self.dest / 'n3_recomp.manifest').read_text(encoding='utf-8'))

    @unittest.skipUnless(shutil.which('cmake') and shutil.which('ninja'), 'needs CMake and Ninja')
    def test_a_rebuild_does_not_run_codegen_on_another_executable(self):
        self.configured_project()
        stamp = self.dest / 'out/build/codegen.stamp'
        result = self.build_codegen()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        generated = stamp.stat().st_mtime_ns

        later = self.xex.stat().st_mtime_ns + 5_000_000_000
        self.xex.write_bytes(fake_xex() + b'another revision')
        os.utime(self.xex, ns=(later, later))
        result = self.build_codegen()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        # CMake wraps its messages.
        output = ' '.join((result.stdout + result.stderr).split())
        self.assertIn('not the executable this build was made for', output)
        self.assertEqual(stamp.stat().st_mtime_ns, generated)

        self.xex.write_bytes(fake_xex())
        os.utime(self.xex, ns=(later, later))
        (self.game / 'default.xexp').write_bytes(b'patch')
        result = self.build_codegen()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn('default.xexp', result.stdout + result.stderr)
        self.assertEqual(stamp.stat().st_mtime_ns, generated)

    @unittest.skipUnless(shutil.which('cmake') and shutil.which('ninja'), 'needs CMake and Ninja')
    def test_a_rebuild_refuses_an_sdk_changed_since_the_bootstrap(self):
        self.configured_project()
        result = self.build_codegen()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        stamp = self.dest / 'out/build/codegen.stamp'
        generated = stamp.stat().st_mtime_ns

        def refused(why):
            later = self.xex.stat().st_mtime_ns + 5_000_000_000
            os.utime(self.xex, ns=(later, later))
            result = self.build_codegen()
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertIn(why, ' '.join((result.stdout + result.stderr).split()))
            self.assertEqual(stamp.stat().st_mtime_ns, generated)

        library = self.sdk / 'lib64/librexapp.so'
        if sys.platform == 'win32':
            library = self.sdk / 'bin/rexapp.dll'
        kept = library.read_bytes()
        library.write_bytes(b'another build')
        refused('is not the file the SDK receipt records')

        # Another SDK installed over the prefix, with a receipt of its own.
        sdk_receipt.write_receipt(self.sdk, {**PIN, 'patches': []}, PIN['commit'],
                                  dict(PIN['submodules']), 'literal status\n', sys.platform)
        refused('names another patches')

        library.write_bytes(kept)
        write_fake_receipt(self.sdk)
        result = self.build_codegen()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    @unittest.skipUnless(shutil.which('cmake') and shutil.which('ninja'), 'needs CMake and Ninja')
    def test_the_build_uses_the_verified_prefix_and_no_other_sdk(self):
        decoy = self.root / 'decoy'
        install_fake_sdk(decoy, receipt=False)
        rexglue, sdl = decoy / 'lib64/cmake/rexglue', decoy / 'lib64/cmake/SDL3'
        output = self.configured_project(
            extra=[f'-Drexglue_DIR={rexglue}', f'-DSDL3_DIR={sdl}', f'-Drexglue_ROOT={decoy}'],
            env={'rexglue_ROOT': str(decoy), 'SDL3_ROOT': str(decoy)})
        self.assertIn(f'fake rexglue from {self.sdk.as_posix()}', output)
        self.assertIn(f'fake SDL3 from {(self.sdk / "lib64/cmake/SDL3").as_posix()}', output)
        self.assertNotIn(decoy.as_posix() + '/lib64', output)

    @unittest.skipUnless(shutil.which('cmake'), 'needs CMake')
    def test_the_build_guard_finds_a_patch_in_a_folder_with_brackets(self):
        folder = self.root / 'N3 [eu] (copy) game'
        folder.mkdir()
        (folder / 'default.xex').write_bytes(fake_xex())
        manifest = self.root / 'manifest.toml'
        manifest.write_text(f'[project]\n[entrypoint]\nfile_path = "{folder.name}/default.xex"\n')
        header = self.root / 'guard.h'
        header.write_text(f'kSupportedXexSha256 =\n    "{hashlib.sha256(fake_xex()).hexdigest()}";\n')
        command = ['cmake', f'-DN3_MANIFEST={manifest}', f'-DN3_GUARD_HEADER={header}', '-P',
                   str(REPO / 'templates/rexglue-host/verify_game.cmake')]
        result = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        (folder / 'default.xexp').write_bytes(b'patch')
        result = subprocess.run(command, capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('default.xexp', result.stderr)

    def test_a_failure_in_codegen_is_reported(self):
        run = bootstrap._run

        def fail_codegen(args):
            if args[1] == 'codegen':
                raise BootstrapError('codegen failed')
            run(args)

        with mock.patch.object(bootstrap, '_run', fail_codegen), \
                self.assertRaisesRegex(BootstrapError, 'codegen failed'):
            self.prepare()
        # The private project stays for inspection.
        self.assertTrue((self.dest / 'n3_recomp_manifest.toml').is_file())

    def test_configure_ignores_the_cmake_package_registry(self):
        command = configure_command(self.dest, self.sdk, None)
        self.assertIn('-DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF', command)
        self.assertIn(f'-DCMAKE_PREFIX_PATH={self.sdk.resolve()}', command)

    @unittest.skipIf(os.name == 'nt', 'symlinks need rights on Windows')
    def test_configure_preserves_clang_plus_plus_symlink_name(self):
        compiler = self.root / 'clang++'
        compiler.symlink_to(self.root / 'clang-21')
        command = configure_command(self.dest, self.sdk, compiler)
        self.assertIn(f'-DCMAKE_CXX_COMPILER={compiler.absolute()}', command)

    def test_a_failed_build_keeps_the_generated_project_and_says_so(self):
        argv = ['bootstrap', '--game-root', 'g', '--sdk', 's', '--destination', 'd', '--build']
        with mock.patch.object(sys, 'argv', argv), \
                mock.patch.object(bootstrap, 'prepare_project', return_value=self.dest), \
                mock.patch.object(bootstrap, '_run',
                                  side_effect=BootstrapError('command failed: cmake')), \
                mock.patch('sys.stderr', new_callable=io.StringIO) as errors:
            self.assertEqual(bootstrap.main(), 1)
        self.assertIn(f'project is kept at {self.dest}', errors.getvalue())


class SdkReceiptTest(unittest.TestCase):
    def test_the_pin_is_the_stable_tag(self):
        self.assertEqual(PIN['version'], '0.15.0')
        self.assertEqual(PIN['commit'], '0a5135fadf3befbf7782a7417cef68c730c5b443')
        self.assertEqual(len([path for path in PIN['submodules'] if path.count('/') == 1]), 17)

    def test_accepts_each_library_folder_an_install_may_use(self):
        for platform, libdir in (('linux', 'lib'), ('linux', 'lib64'),
                                 ('linux', 'lib/x86_64-linux-gnu'), ('win32', 'lib')):
            with self.subTest(platform=platform, libdir=libdir), \
                    tempfile.TemporaryDirectory() as temp:
                sdk = Path(temp)
                install_fake_sdk(sdk, platform, libdir)
                sdk_receipt.verify_receipt(sdk, PIN, platform)

    def test_an_incomplete_install_gets_no_receipt(self):
        for platform in ('linux', 'win32'):
            for name in sdk_tree(platform):
                # A header of no particular use stands for the rest of the SDK.
                if name in ('include/rex/memory.h', 'lib64/cmake/rexglue/rexglueTargets.cmake'):
                    continue
                with self.subTest(platform=platform, name=name), \
                        tempfile.TemporaryDirectory() as temp:
                    sdk = Path(temp)
                    install_fake_sdk(sdk, platform, receipt=False)
                    (sdk / name).unlink()
                    with self.assertRaisesRegex(sdk_receipt.ReceiptError,
                                                re.escape(Path(name).name)):
                        write_fake_receipt(sdk, platform)

    def test_the_receipt_keeps_the_submodule_status_as_git_printed_it(self):
        with tempfile.TemporaryDirectory() as temp:
            sdk = Path(temp)
            install_fake_sdk(sdk)
            receipt = json.loads((sdk / sdk_receipt.RECEIPT_NAME).read_text(encoding='utf-8'))
            self.assertEqual(receipt['submodule_status'], 'literal status\n')

    def test_a_receipt_that_is_not_an_object_is_refused(self):
        with tempfile.TemporaryDirectory() as temp:
            sdk = Path(temp)
            install_fake_sdk(sdk)
            for content in ('[]', 'null', '"text"', '{"files": []}'):
                with self.subTest(content):
                    (sdk / sdk_receipt.RECEIPT_NAME).write_text(content, encoding='utf-8')
                    with self.assertRaises(sdk_receipt.ReceiptError):
                        sdk_receipt.verify_receipt(sdk, PIN, sys.platform)

    def test_the_source_state_reports_the_submodules_as_git_prints_them(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)

            def git(repo, *args):
                return subprocess.run(
                    ['git', '-C', str(repo), '-c', 'user.name=t', '-c', 'user.email=t@t',
                     '-c', 'commit.gpgsign=false', '-c', 'protocol.file.allow=always', *args],
                    check=True, capture_output=True, text=True).stdout

            for name in ('lib', 'sdk'):
                (root / name).mkdir()
                git(root / name, 'init', '-q')
                (root / name / 'a').write_text(name)
                git(root / name, 'add', 'a')
                git(root / name, 'commit', '-qm', 'a')
            git(root / 'sdk', 'submodule', 'add', '-q', str(root / 'lib'), 'thirdparty/lib')
            git(root / 'sdk', 'commit', '-qm', 'submodule')
            pinned = git(root / 'lib', 'rev-parse', 'HEAD').strip()
            pin = {'version': '0.15.0', 'commit': git(root / 'sdk', 'rev-parse', 'HEAD').strip(),
                   'submodules': {'thirdparty/lib': pinned}}
            self.assertEqual(sdk_receipt.source_state(root / 'sdk', pin),
                             (pin['commit'], pin['submodules'],
                              git(root / 'sdk', 'submodule', 'status', '--recursive')))

    def test_the_source_must_be_the_pinned_commit_and_clean(self):
        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp)

            def git(*args):
                return subprocess.run(
                    ['git', '-C', str(source), '-c', 'user.name=t', '-c', 'user.email=t@t',
                     '-c', 'commit.gpgsign=false', *args],
                    check=True, capture_output=True, text=True).stdout.strip()

            git('init', '-q')
            (source / 'a').write_text('a')
            git('add', 'a')
            git('commit', '-qm', 'a')
            pin = {'version': '0.15.0', 'commit': git('rev-parse', 'HEAD'), 'submodules': {}}
            self.assertEqual(sdk_receipt.source_state(source, pin), (pin['commit'], {}, ''))
            with self.assertRaisesRegex(sdk_receipt.ReceiptError, 'commit'):
                sdk_receipt.source_state(source, dict(pin, commit='0' * 40))
            with self.assertRaisesRegex(sdk_receipt.ReceiptError, 'submodules'):
                sdk_receipt.source_state(source, dict(pin, submodules={'thirdparty/x': '0' * 40}))
            (source / 'a').write_text('patched')
            with self.assertRaisesRegex(sdk_receipt.ReceiptError, 'modified'):
                sdk_receipt.source_state(source, pin)

    def test_the_source_must_carry_exactly_the_pinned_patch(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / 'sdk'
            source.mkdir()

            def git(*args):
                return subprocess.run(
                    ['git', '-C', str(source), '-c', 'user.name=t', '-c', 'user.email=t@t',
                     '-c', 'commit.gpgsign=false', *args],
                    check=True, capture_output=True, text=True).stdout

            git('init', '-q')
            (source / 'a').write_bytes(b'one\n')
            git('add', 'a')
            git('commit', '-qm', 'a')
            (source / 'a').write_bytes(b'two\n')
            (source / 'added').write_bytes(b'new file\n')
            git('add', '-N', 'added')
            patch = root / 'fix.patch'
            patch.write_bytes(git('diff').encode())
            git('reset', '-q')
            pin = {'version': '0.15.0', 'commit': git('rev-parse', 'HEAD').strip(), 'submodules': {},
                   'patches': [{'path': 'fix.patch',
                                'sha256': hashlib.sha256(patch.read_bytes()).hexdigest()}]}
            state = lambda pinned=pin: sdk_receipt.source_state(source, pinned, root)
            self.assertEqual(state(), (pin['commit'], {}, ''))

            (source / 'stray').write_text('x')
            with self.assertRaisesRegex(sdk_receipt.ReceiptError, 'modified'):
                state()
            (source / 'stray').unlink()
            (source / 'a').write_bytes(b'two\nthree\n')
            with self.assertRaisesRegex(sdk_receipt.ReceiptError, 'patches'):
                state()
            (source / 'a').write_bytes(b'one\n')
            (source / 'added').unlink()
            with self.assertRaisesRegex(sdk_receipt.ReceiptError, 'patches'):
                state()
            other = dict(pin, patches=[dict(pin['patches'][0], sha256='0' * 64)])
            with self.assertRaisesRegex(sdk_receipt.ReceiptError, 'fix.patch'):
                state(other)

    def test_a_patch_may_be_pinned_for_a_submodule(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / 'sdk'

            def git(repo, *args):
                return subprocess.run(
                    ['git', '-C', str(repo), '-c', 'user.name=t', '-c', 'user.email=t@t',
                     '-c', 'commit.gpgsign=false', '-c', 'protocol.file.allow=always', *args],
                    check=True, capture_output=True, text=True).stdout

            for name in ('lib', 'sdk'):
                (root / name).mkdir()
                git(root / name, 'init', '-q')
                (root / name / 'a').write_bytes(b'one\n')
                git(root / name, 'add', 'a')
                git(root / name, 'commit', '-qm', 'a')
            for name in ('thirdparty/lib', 'thirdparty/other'):
                git(source, 'submodule', 'add', '-q', str(root / 'lib'), name)
            git(source, 'commit', '-qm', 'submodules')
            lib, other = source / 'thirdparty/lib', source / 'thirdparty/other'
            recorded = git(lib, 'rev-parse', 'HEAD').strip()
            other_original = (other / 'a').read_bytes()

            def patch_of(repo, name, **entry):
                (repo / 'a').write_bytes(b'two\n')
                (repo / 'added').write_bytes(b'new file\n')
                git(repo, 'add', '-N', 'added')
                (root / name).write_bytes(git(repo, 'diff', '--ignore-submodules=all').encode())
                git(repo, 'reset', '-q')
                (repo / 'a').write_bytes(b'one\n')
                (repo / 'added').unlink()
                return dict(entry, path=name,
                            sha256=hashlib.sha256((root / name).read_bytes()).hexdigest())

            def apply(repo, patch):
                git(repo, 'apply', str(root / patch['path']))

            in_root = patch_of(source, 'root.patch')
            in_lib = patch_of(lib, 'lib.patch', submodule='thirdparty/lib')
            pin = {'version': '0.15.0', 'commit': git(source, 'rev-parse', 'HEAD').strip(),
                   'submodules': {'thirdparty/lib': recorded, 'thirdparty/other': recorded},
                   'patches': [in_root, in_lib]}

            def check(pinned=pin):
                return sdk_receipt.source_state(source, pinned, root)

            def refuses(message, pinned=pin):
                with self.assertRaisesRegex(sdk_receipt.ReceiptError, message):
                    check(pinned)

            apply(source, in_root)
            refuses('thirdparty/lib.*lib.patch')  # the submodule patch is not applied
            apply(lib, in_lib)
            self.assertEqual(check()[:2], (pin['commit'], pin['submodules']))
            # Only what the pin names is excused.
            refuses('modified', dict(pin, patches=[in_root]))
            refuses('thirdparty/nope', dict(pin, patches=[
                in_root, dict(in_lib, submodule='thirdparty/nope')]))
            (lib / 'stray').write_text('x')
            refuses('thirdparty/lib.*modified')
            (lib / 'stray').unlink()
            (lib / 'a').write_bytes(b'two\nthree\n')
            refuses('thirdparty/lib.*lib.patch')
            (lib / 'a').write_bytes(b'two\n')
            (other / 'a').write_bytes(b'changed\n')
            refuses('modified')
            (other / 'a').write_bytes(other_original)
            check()
            # A patched submodule is still the recorded commit, staged or not.
            git(lib, 'commit', '-qam', 'moved')
            refuses('recorded commits')
            git(source, 'add', 'thirdparty/lib')
            refuses('differ from the pinned list')

    def test_the_pinned_patches_are_the_files_in_the_repository(self):
        self.assertTrue(PIN['patches'])
        for patch in PIN['patches']:
            content = (REPO / patch['path']).read_bytes()
            self.assertEqual(hashlib.sha256(content).hexdigest(), patch['sha256'], patch['path'])


if __name__ == '__main__':
    unittest.main()

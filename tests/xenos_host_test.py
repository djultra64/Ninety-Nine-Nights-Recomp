"""Startup scenarios of the player's program, run on tests/xenos_host_probe.cpp.

CTest passes the probe's path. Nothing here starts the game or opens a window.
"""

from contextlib import contextmanager
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

PROBE = None


@contextmanager
def hold_profile_lock(path):
    if os.name != 'nt':
        import fcntl

        with path.open('w') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            yield
        return

    import ctypes
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL('kernel32', use_last_error=True)
    create_file = kernel32.CreateFileW
    create_file.argtypes = (wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                            wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE)
    create_file.restype = wintypes.HANDLE
    close_handle = kernel32.CloseHandle
    close_handle.argtypes = (wintypes.HANDLE,)
    close_handle.restype = wintypes.BOOL
    generic_read_write, open_always, normal_file = 0xC0000000, 4, 0x80
    handle = create_file(str(path), generic_read_write, 0, None, open_always, normal_file, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        yield
    finally:
        close_handle(handle)


class HostTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.profile = self.root / 'profile'
        self.profile.mkdir()

    def probe(self, *args, probe=None, cwd=None, expect=0, variables=()):
        env = {name: value for name, value in os.environ.items()
               if not name.startswith(('REX_', 'RECOMPLAUNCHER_'))}
        env['N3_NO_DIALOGS'] = '1'
        env.update(variables)
        run = subprocess.run([str(probe or PROBE), *map(str, args)], env=env, cwd=cwd or self.root,
                             capture_output=True, timeout=60)
        output = run.stdout.decode('utf-8', 'replace')
        errors = run.stderr.decode('utf-8', 'replace')
        self.assertEqual(run.returncode, expect, output + errors)
        values = dict(line[len('probe:'):].split('=', 1)
                      for line in output.splitlines() if line.startswith('probe:'))
        return values, output, errors


class BootTest(HostTest):
    """The player opens the program: no arguments, no files to edit."""

    HOSTILE_CONFIG = ('[app]\n'
                      'user_root = "elsewhere"\n'
                      '[title]\n'
                      'game_root = "elsewhere"\n')

    def setUp(self):
        super().setUp()
        # Spaces and non-ASCII, as a player's folder may have.
        self.home = self.root / 'N3 with spaces 日本'
        self.home.mkdir()
        self.elsewhere = self.root / 'elsewhere'
        self.elsewhere.mkdir()
        self.user_home = self.root / 'user home'
        self.user_home.mkdir()
        self.program = self.home / PROBE.name
        shutil.copy2(PROBE, self.program)
        for library in PROBE.parent.iterdir():
            if library.suffix.lower() == '.dll':
                shutil.copy2(library, self.home / library.name)
        # Everything the program writes goes in here.
        self.data = self.home / 'recompdata'
        self.game = self.data / 'game'
        self.install_game(self.game)
        # The SDK's defaults would load this; the player's program must not.
        (self.home / 'n3_recomp.toml').write_text(self.HOSTILE_CONFIG, encoding='utf-8')
        self.initial = self.beside_the_data()

    def install_game(self, folder, xex=b'abc'):
        folder.mkdir(parents=True, exist_ok=True)
        (folder / 'default.xex').write_bytes(xex)

    def beside_the_data(self):
        return sorted(path.name for path in self.home.iterdir() if path.name != 'recompdata')

    def run_program(self, *args, variables=(), expect=0):
        # Where the SDK's own default profile would go.
        own = {'HOME': str(self.user_home), 'XDG_DATA_HOME': str(self.user_home),
               'XDG_CONFIG_HOME': str(self.user_home), 'XDG_CACHE_HOME': str(self.user_home)}
        return self.probe(*args, probe=self.program, cwd=self.elsewhere, expect=expect,
                          variables=own | dict(variables))

    def logs(self, data=None):
        folder = (data or self.data) / 'logs'
        files = [path for path in folder.rglob('*') if path.is_file()]
        return ''.join(path.read_text('utf-8', 'replace') for path in files).replace('\\', '/')

    def assertSamePath(self, text, path):
        self.assertTrue(text, 'no path')
        self.assertEqual(Path(text), path)

    def assertStartupError(self, errors, *parts):
        for part in parts:
            self.assertIn(part, errors.replace('\\', '/'))

    def assertWroteOnlyData(self):
        self.assertEqual(list(self.elsewhere.iterdir()), [])
        self.assertEqual(list(self.user_home.iterdir()), [])
        self.assertEqual(self.beside_the_data(), self.initial)

    def assertPortable(self, values, data):
        for name in ('app.root', 'app.user_root'):
            self.assertSamePath(values[name], data)
        self.assertSamePath(values['app.cache_root'], data / 'cache' / 'rexglue-0.15.0')
        self.assertSamePath(values['app.log_root'], data / 'logs')
        self.assertSamePath(values['game'], data / 'game')
        self.assertEqual(values['config_file'], '')
        self.assertIn((data / 'game').as_posix(), self.logs(data))
        self.assertEqual(list(data.rglob('*.toml')), [])
        self.assertEqual(list(data.rglob('*.ini')), [])

    def test_without_arguments_everything_stays_in_the_game_folder(self):
        values, _, _ = self.run_program()
        self.assertPortable(values, self.data)
        self.assertWroteOnlyData()

    def test_no_environment_or_config_file_moves_the_program(self):
        other = self.root / 'other'
        other.mkdir()
        (self.data / 'n3_recomp.toml').write_text(self.HOSTILE_CONFIG, encoding='utf-8')
        config = self.root / 'other.toml'
        config.write_text(self.HOSTILE_CONFIG, encoding='utf-8')
        values, _, _ = self.run_program(variables={
            'REX_APP_ROOT': str(other), 'REX_APP_USER_ROOT': str(other),
            'REX_APP_CACHE_ROOT': str(other), 'REX_APP_LOG_ROOT': str(other),
            'REX_APP_CONFIG_FILE': str(config), 'REX_LOG_FILE_NAME': str(other / 'n3.log'),
            'REX_TITLE_GAME_ROOT': str(other)})
        for name in ('app.root', 'app.user_root'):
            self.assertSamePath(values[name], self.data)
        self.assertSamePath(values['game'], self.game)
        self.assertEqual(values['config_file'], '')
        self.assertEqual(values['log.file_name'], '')
        self.assertEqual(list(other.iterdir()), [])
        self.assertWroteOnlyData()

    @unittest.skipUnless(sys.platform.startswith('linux'), 'Mesa on Linux')
    def test_the_mesa_cache_defaults_to_the_portable_cache_folder(self):
        from unittest.mock import patch

        with patch.dict(os.environ):
            os.environ.pop('MESA_SHADER_CACHE_DIR', None)
            values, _, _ = self.run_program()
        self.assertSamePath(values['mesa_cache'], self.data / 'cache' / 'rexglue-0.15.0')

    @unittest.skipUnless(sys.platform.startswith('linux'), 'Mesa on Linux')
    def test_mesa_uses_the_absolute_location_of_a_relative_cache_override(self):
        from unittest.mock import patch

        with patch.dict(os.environ):
            os.environ.pop('MESA_SHADER_CACHE_DIR', None)
            values, _, _ = self.run_program('--app.cache_root=other-cache')
        self.assertSamePath(values['app.cache_root'], self.elsewhere / 'other-cache')
        self.assertSamePath(values['mesa_cache'], self.elsewhere / 'other-cache')

    @unittest.skipUnless(sys.platform.startswith('linux'), 'Mesa on Linux')
    def test_a_mesa_cache_environment_override_is_respected(self):
        cache = self.root / 'driver cache'
        values, _, _ = self.run_program(variables={'MESA_SHADER_CACHE_DIR': str(cache)})
        self.assertSamePath(values['mesa_cache'], cache)

    @unittest.skipUnless(sys.platform.startswith('linux'), 'KDialog on Linux')
    def test_missing_game_tries_kdialog_before_sdl_video_initializes(self):
        from unittest.mock import patch

        shutil.rmtree(self.game)
        helpers = self.root / 'helpers'
        helpers.mkdir()
        kdialog = helpers / 'kdialog'
        kdialog.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$DIALOG_CAPTURE"\n')
        kdialog.chmod(0o700)
        capture = self.root / 'dialog-arguments'
        variables = {'N3_NO_DIALOGS': '0', 'WAYLAND_DISPLAY': 'wayland-test',
                     'PATH': str(helpers), 'DIALOG_CAPTURE': str(capture)}
        with patch.dict(os.environ):
            os.environ.pop('DISPLAY', None)
            self.run_program(variables=variables, expect=1)
            self.assertTrue(capture.is_file(), 'startup did not launch KDialog')
            self.assertIn('is missing', capture.read_text())
            capture.unlink()
            kdialog.write_text('#!/bin/sh\nexit 127\n')
            zenity = helpers / 'zenity'
            zenity.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$DIALOG_CAPTURE"\n')
            zenity.chmod(0o700)
            self.run_program(variables=variables, expect=1)
            self.assertTrue(capture.is_file(), 'failed KDialog did not fall back to Zenity')
            self.assertIn('--no-markup', capture.read_text())
            self.assertIn('is missing', capture.read_text())
            capture.unlink()
            self.run_program(variables=variables | {'N3_NO_DIALOGS': '1'}, expect=1)
        self.assertFalse(capture.exists(), 'dialog suppression must bypass KDialog')

    def test_the_launcher_variable_moves_all_the_data(self):
        moved = self.root / 'Launcher data 日本'
        self.install_game(moved / 'game')
        values, _, _ = self.run_program(variables={'RECOMPLAUNCHER_DATA': str(moved)})
        self.assertPortable(values, moved)
        self.assertEqual([path.name for path in self.data.iterdir()], ['game'])
        self.assertWroteOnlyData()

    def test_a_relative_launcher_variable_counts_from_the_program_folder(self):
        moved = self.home / 'datos' / '日本'
        self.install_game(moved / 'game')
        self.initial = self.beside_the_data()
        values, _, _ = self.run_program(variables={'RECOMPLAUNCHER_DATA': 'datos/日本'})
        self.assertPortable(values, moved)
        self.assertWroteOnlyData()

    def test_an_empty_launcher_variable_counts_as_unset(self):
        values, _, _ = self.run_program(variables={'RECOMPLAUNCHER_DATA': ''})
        self.assertSamePath(values['app.user_root'], self.data)

    def assertRefused(self, *args, variables=(), extra=()):
        """Nothing is created: neither in the game data nor around it."""
        before = sorted(self.game.rglob('*'))
        values, _, errors = self.run_program(*args, variables=variables, expect=1)
        self.refusal = errors
        self.assertNotIn('started', values)
        self.assertStartupError(errors, 'inside the game data')
        self.assertEqual(sorted(self.game.rglob('*')), before)
        self.assertEqual(sorted(self.data.iterdir()), sorted([self.game, *extra]))
        self.assertWroteOnlyData()

    def test_a_data_folder_inside_the_game_data_is_refused(self):
        # An absolute path, and relative ones that count from the program folder.
        for value in (str(self.game), 'recompdata/game', 'recompdata/game/otra'):
            with self.subTest(value=value):
                self.assertRefused(variables={'RECOMPLAUNCHER_DATA': value})

    @staticmethod
    def link(target, alias):
        if os.name == 'nt':
            import _winapi
            _winapi.CreateJunction(str(target), str(alias))
        else:
            alias.symlink_to(target, target_is_directory=True)

    @staticmethod
    def remove_link(alias):
        if not os.path.lexists(alias):
            return
        if os.name == 'nt':
            os.rmdir(alias)
        else:
            alias.unlink()

    def test_a_link_into_the_game_data_is_refused_too(self):
        # Into a subfolder: only the resolved path shows where it leads.
        inside = self.game / 'datos'
        inside.mkdir()
        alias = self.root / 'alias'
        self.link(inside, alias)
        self.assertRefused(variables={'RECOMPLAUNCHER_DATA': str(alias)})

    def test_a_link_inside_the_data_folder_may_not_lead_into_the_game_data(self):
        # The SDK writes the title's folder under the data folder and creates it.
        inside = self.game / 'datos'
        inside.mkdir()
        for name, target in (('4D5307DB', self.game), ('contenido', inside)):
            with self.subTest(name=name):
                alias = self.data / name
                self.link(target, alias)
                self.addCleanup(self.remove_link, alias)
                self.assertRefused(extra=[alias])
                self.assertIn('leads inside the game data', self.refusal)
                self.remove_link(alias)

    def test_the_game_link_and_other_links_elsewhere_are_allowed(self):
        # The program reads the game through the link the build makes.
        prepared = self.root / 'prepared'
        self.install_game(prepared)
        shutil.rmtree(self.game)
        self.link(prepared, self.game)
        self.addCleanup(self.remove_link, self.game)
        unrelated = self.root / 'unrelated'
        unrelated.mkdir()
        self.link(unrelated, self.data / 'otros')
        self.addCleanup(self.remove_link, self.data / 'otros')
        values, _, _ = self.run_program()
        self.assertEqual(values['started'], '1')

    def test_no_chosen_folder_may_be_inside_the_game_data(self):
        for option in (f'--app.root={self.game / "app"}',
                       f'--app.user_root={self.game / "perfil"}',
                       f'--app.cache_root={self.game / "cache"}',
                       f'--app.log_root={self.game / "logs"}',
                       f'--log.file_name={self.game / "n3.log"}',
                       f'--log.file_name={self.game / "default.xex"}',
                       f'--user_data_root={self.game / "perfil"}',
                       f'--cache_root={self.game / "cache"}',
                       f'--log_file={self.game / "default.xex"}'):
            with self.subTest(option=option.split('=')[0]):
                self.assertRefused(option)
        self.assertEqual((self.game / 'default.xex').read_bytes(), b'abc')

    def test_a_log_option_takes_only_a_file_name(self):
        # The SDK appends to an absolute path as it is: the journal of the
        # choices or a save would be corrupted.
        journal = self.data / 'resolution.stable'
        journal.write_bytes(b'N3S5 1280 720 off windowed en on 4\n')
        save = self.data / 'E000000000000001' / '4D5307DB' / 'save.bin'
        save.parent.mkdir(parents=True)
        save.write_bytes(b'a save of the player')
        logs = self.data / 'logs'
        logs.mkdir()
        cases = [(f'--log_file={journal}',), (f'--log.file_name={save}',),
                 ('--log_file', str(journal)), ('--log_file=../resolution.stable',),
                 (f'--log.file_name=../{save.relative_to(self.data).as_posix()}',)]
        kept = {path: path.read_bytes() for path in (journal, save)}
        before = sorted(self.data.rglob('*'))
        for args in cases:
            with self.subTest(args=args):
                values, _, errors = self.run_program(*args, expect=1)
                self.assertNotIn('started', values)
                self.assertStartupError(errors, 'will not write its log', logs.as_posix())
                self.assertEqual({path: path.read_bytes() for path in kept}, kept)
                self.assertEqual(sorted(self.data.rglob('*')), before)
                self.assertWroteOnlyData()

    def test_the_command_line_still_wins(self):
        other = self.root / 'Other game 日本'
        self.install_game(other)
        profile = self.root / 'otro perfil'
        values, _, _ = self.run_program(f'--title.game_root={other}',
                                        f'--app.user_root={profile}', '--log.file_name=otro.log')
        self.assertSamePath(values['game'], other)
        self.assertSamePath(values['app.user_root'], profile)
        # The cache follows the profile, as in the SDK.
        self.assertSamePath(values['app.cache_root'], profile / 'cache' / 'rexglue-0.15.0')
        # The SDK numbers each run's file.
        self.assertEqual([path.name for path in (self.data / 'logs').iterdir()],
                         ['otro.log_001.log'])

    def test_the_option_names_of_rc2_are_still_taken(self):
        other = self.root / 'Other game'
        self.install_game(other)
        profile = self.root / 'otro perfil'
        cache = self.root / 'otra cache'
        values, _, _ = self.run_program(f'--game_data_root={other}',
                                        f'--user_data_root={profile}', f'--cache_root={cache}')
        self.assertSamePath(values['game'], other)
        self.assertSamePath(values['app.user_root'], profile)
        self.assertSamePath(values['app.cache_root'], cache)

    def test_the_last_profile_given_is_the_one_used(self):
        # By either name: a launcher may give one and the player add the other.
        launcher, copy = self.root / 'perfil', self.root / 'copia'
        for first, last in (('app.user_root', 'user_data_root'),
                            ('user_data_root', 'app.user_root'),
                            ('app.user_root', 'app.user_root')):
            with self.subTest(first=first, last=last):
                values, _, _ = self.run_program(f'--{first}={launcher}', f'--{last}={copy}')
                self.assertSamePath(values['app.user_root'], copy)
                self.assertFalse(launcher.exists())

    def test_the_game_keeps_its_pacing_whatever_it_is_asked(self):
        # The measurement host's option would uncap the game: the engine would
        # no longer wait for its own frame deadline.
        cases = ((('--n3.frame_rate=0',), {}),
                 ((), {'REX_N3_FRAME_RATE': '0'}),
                 (('--n3_frame_rate=0',), {}),
                 (('--n3.frame_rate=0',), {'REX_N3_FRAME_RATE': '0'}),
                 ((), {}))
        for args, variables in cases:
            with self.subTest(args=args, variables=variables):
                values, _, _ = self.run_program(*args, variables=variables)
                self.assertEqual(values['n3.frame_rate'], 'original')
                self.assertEqual(values['skips_wait'], '0')

    def test_the_sdk_panels_and_toast_are_off_whatever_is_asked(self):
        for args, variables in (((), {}),
                                (('--ui.bind.console=F1', '--ui.bind.settings=F2',
                                  '--ui.achievement_notifications=true'), {}),
                                (('--bind.debug=F5',), {'REX_UI_BIND_ACHIEVEMENTS': 'F6'})):
            with self.subTest(args=args, variables=variables):
                values, _, _ = self.run_program(*args, variables=variables)
                for name in ('debug', 'console', 'settings', 'achievements'):
                    self.assertEqual(values[f'ui.bind.{name}'], '', name)
                self.assertEqual(values['ui.achievement_notifications'], 'false')

    def test_unloading_the_title_forgets_its_movies(self):
        values, _, _ = self.run_program()
        self.assertEqual(values['movie_open'], '1')
        self.assertEqual(values['movie_open_after_unload'], '0')

    def test_the_guest_keeps_its_vertical_blank(self):
        # The VSync row only permits tearing: the guest's own pacing stays.
        for args, variables in ((('--gpu.vsync=false',), {}), ((), {'REX_GPU_VSYNC': 'false'})):
            with self.subTest(args=args, variables=variables):
                values, _, _ = self.run_program(*args, variables=variables)
                self.assertEqual(values['gpu.vsync'], 'true')
        # Its rate is the refresh rate of the guest's screen, unless given one.
        for args, variables in ((('--gpu.vblank_rate=120',), {}),
                                ((), {'REX_GPU_VBLANK_RATE': '30'}),
                                (('--ui.video_mode_refresh_rate=50',), {}),
                                (('--video_mode_refresh_rate=120',), {}),
                                ((), {'REX_UI_VIDEO_MODE_REFRESH_RATE': '50'})):
            with self.subTest(args=args, variables=variables):
                values, _, _ = self.run_program(*args, variables=variables)
                self.assertEqual((values['gpu.vblank_rate'], values['guest_refresh_hz']),
                                 ('0', '60'))

    def test_an_ignored_pacing_option_is_in_the_log(self):
        self.run_program('--n3.frame_rate=0')
        self.assertIn('ignores --n3.frame_rate=0', self.logs())

    def test_another_copy_of_the_game_ends_this_one_before_it_writes(self):
        self.data.mkdir(exist_ok=True)
        with hold_profile_lock(self.data / 'resolution.lock'):
            values, _, errors = self.run_program(expect=75)
        self.assertNotIn('started', values)
        self.assertStartupError(errors, 'cannot open the profile folder', 'recompdata')
        # Not even the log, which the running copy may have open.
        self.assertEqual(sorted(path.name for path in self.data.iterdir()),
                         ['game', 'resolution.lock'])

    def test_a_data_folder_that_cannot_be_written_is_reported(self):
        blocked = self.root / 'ocupado'
        blocked.write_text('not a folder')
        values, _, errors = self.run_program(f'--app.user_root={blocked}', expect=1)
        self.assertNotIn('started', values)
        self.assertStartupError(errors, 'cannot open the profile folder', 'ocupado')

    @unittest.skipIf(os.name == 'nt' or os.geteuid() == 0, 'a folder that refuses its owner')
    def test_a_folder_that_refuses_new_files_is_reported(self):
        # The lock of an earlier run can still be opened in a read-only profile.
        logs = self.data / 'logs'
        logs.mkdir()
        (self.data / 'resolution.lock').write_bytes(b'')
        before = sorted(self.data.rglob('*'))
        for folder in (self.data, logs):
            with self.subTest(folder=folder.name):
                folder.chmod(0o500)
                self.addCleanup(folder.chmod, 0o700)
                values, _, errors = self.run_program(expect=1)
                folder.chmod(0o700)
                self.assertNotIn('started', values)
                self.assertStartupError(errors, f'cannot write in {folder.as_posix()},')
                self.assertEqual(sorted(self.data.rglob('*')), before)
                self.assertWroteOnlyData()

    def test_the_check_of_the_folders_leaves_nothing_behind(self):
        self.run_program()
        self.assertEqual(list(self.data.rglob('.n3-*')), [])

    def test_a_missing_game_is_reported_before_anything_is_written(self):
        shutil.rmtree(self.game)
        values, _, errors = self.run_program(expect=1)
        self.assertNotIn('started', values)
        self.assertStartupError(errors, 'is missing', (self.game / 'default.xex').as_posix())
        self.assertEqual(list(self.data.iterdir()), [])
        self.assertWroteOnlyData()

    def test_a_different_xex_is_reported(self):
        self.install_game(self.game, b'abd')
        values, _, errors = self.run_program(expect=1)
        self.assertNotIn('started', values)
        self.assertStartupError(errors, 'SHA-256', 'default.xex')


# A permission to tear of the backend the player's program uses.
PRESENT_PERMISSION = ('gpu.d3d12.allow_tearing' if os.name == 'nt'
                      else 'gpu.vulkan.allow_present_mode_immediate')


class SavedChoicesTest(BootTest.__base__):
    """The choices of the game's own Video page reach the SDK before it uses them."""

    SETTINGS = ('ui.fullscreen', 'kernel.user_language', 'gpu.present_allow_tearing',
                'gpu.anisotropic_override', 'gpu.resolution_scale_x', 'gpu.resolution_scale_y',
                'gpu.xenos.swap_post_effect')

    def boot(self, record, *args, variables=()):
        data = self.root / 'data'
        game = data / 'game'
        game.mkdir(parents=True, exist_ok=True)
        (game / 'default.xex').write_bytes(b'abc')
        stable = data / 'resolution.stable'
        if record is not None:
            stable.write_bytes(record.encode() + b'\n')
        before = stable.read_bytes() if stable.exists() else None
        values, _, errors = self.probe(*args, variables={'RECOMPLAUNCHER_DATA': str(data),
                                                        **dict(variables)})
        self.assertEqual(values.get('started'), '1', errors)
        # Booting never writes the record.
        self.assertEqual(stable.read_bytes() if stable.exists() else None, before)
        return values

    def chosen(self, record, *args, **kwargs):
        values = self.boot(record, *args, **kwargs)
        return {name: values[name] for name in self.SETTINGS}

    def test_without_a_record_the_factory_choices_apply(self):
        self.assertEqual(self.chosen(None), {
            'ui.fullscreen': 'true', 'kernel.user_language': '1',
            'gpu.present_allow_tearing': 'false', 'gpu.anisotropic_override': '3',
            # 1080p, the factory output, is drawn at twice the guest's size.
            'gpu.resolution_scale_x': '2', 'gpu.resolution_scale_y': '2',
            'gpu.xenos.swap_post_effect': 'none'})

    def test_the_saved_choices_reach_the_options(self):
        cases = (
            ('N3S5 3840 2160 off windowed es off 16',
             ('false', '5', 'true', '5', '3', 'none')),
            ('N3S5 2560 1440 fxaa fullscreen fr on off',
             ('true', '4', 'false', '-1', '2', 'fxaa_extreme')),
            ('N3S5 1920 1080 ssaa windowed de on 2',
             ('false', '3', 'false', '2', '3', 'none')),
            # The older records keep the factory values of what they lack.
            ('N3S1 1280 720', ('true', '1', 'false', '3', '1', 'none')),
            ('N3S3 1280 720 off windowed', ('false', '1', 'false', '3', '1', 'none')),
        )
        for record, (fullscreen, language, tearing, anisotropic, scale, effect) in cases:
            with self.subTest(record=record):
                self.assertEqual(self.chosen(record), {
                    'ui.fullscreen': fullscreen, 'kernel.user_language': language,
                    'gpu.present_allow_tearing': tearing,
                    'gpu.anisotropic_override': anisotropic,
                    'gpu.resolution_scale_x': scale, 'gpu.resolution_scale_y': scale,
                    'gpu.xenos.swap_post_effect': effect})

    def test_the_saved_choices_govern_over_the_environment(self):
        values = self.chosen('N3S5 1920 1080 off windowed es on 4',
                             variables={'REX_UI_FULLSCREEN': 'true',
                                        'REX_KERNEL_USER_LANGUAGE': '3',
                                        'REX_GPU_RESOLUTION_SCALE_X': '7'})
        self.assertEqual((values['ui.fullscreen'], values['kernel.user_language'],
                          values['gpu.resolution_scale_x']), ('false', '5', '2'))

    def test_the_command_line_holds_each_choice(self):
        record = 'N3S5 1920 1080 fxaa windowed es off 16'
        values = self.chosen(record, '--ui.fullscreen=true', '--kernel.user_language=4',
                             '--gpu.present_allow_tearing=false',
                             '--gpu.anisotropic_override=0',
                             '--gpu.xenos.swap_post_effect=none')
        self.assertEqual((values['ui.fullscreen'], values['kernel.user_language'],
                          values['gpu.present_allow_tearing'],
                          values['gpu.anisotropic_override'],
                          values['gpu.xenos.swap_post_effect']),
                         ('true', '4', 'false', '0', 'none'))
        # The names RC2 took still hold theirs.
        values = self.chosen(record, '--fullscreen', '--user_language=4',
                             '--anisotropic_override=0', '--swap_post_effect=none')
        self.assertEqual((values['ui.fullscreen'], values['kernel.user_language'],
                          values['gpu.anisotropic_override'],
                          values['gpu.xenos.swap_post_effect']),
                         ('true', '4', '0', 'none'))

    def change(self, record, changes, *args):
        data = self.root / 'data'
        game = data / 'game'
        game.mkdir(parents=True, exist_ok=True)
        (game / 'default.xex').write_bytes(b'abc')
        (data / 'resolution.stable').write_bytes(record.encode() + b'\n')
        values, _, errors = self.probe(*args, variables={'RECOMPLAUNCHER_DATA': str(data),
                                                        'N3_PROBE_MENU': changes})
        self.assertEqual(values.get('started'), '1', errors)
        return values, (data / 'resolution.stable').read_text().strip()

    def test_the_video_page_applies_vsync_and_the_filter_at_once(self):
        record = 'N3S5 1280 720 off windowed en on 4'
        values, saved = self.change(record, 'vsync-previous filter-next')
        self.assertEqual(values['menu.vsync-previous'], 'consumed')
        self.assertEqual(values['menu.filter-next'], 'consumed')
        self.assertEqual(values['after.gpu.present_allow_tearing'], 'true')
        self.assertEqual(values['after.gpu.anisotropic_override'], '4')
        self.assertEqual(saved, 'N3S5 1280 720 off windowed en off 8')
        # And the next start takes what was saved.
        chosen = self.chosen(saved)
        self.assertEqual(chosen['gpu.present_allow_tearing'], 'true')
        self.assertEqual(chosen['gpu.anisotropic_override'], '4')

    def test_what_the_command_line_holds_does_not_change_in_the_menu(self):
        record = 'N3S5 1280 720 off windowed en on 4'
        values, saved = self.change(record, 'vsync-previous filter-next',
                                    '--gpu.present_allow_tearing=false',
                                    '--gpu.anisotropic_override=1')
        self.assertEqual(values['after.gpu.present_allow_tearing'], 'false')
        self.assertEqual(values['after.gpu.anisotropic_override'], '1')
        self.assertEqual(saved, record)

    def test_a_negated_option_holds_its_choice(self):
        record = 'N3S5 1920 1080 off fullscreen es on 4'
        for args, fullscreen in ((('--no-ui.fullscreen',), 'false'),
                                 (('--no-fullscreen',), 'false'),
                                 # The last one given wins, by either name.
                                 (('--no-fullscreen', '--ui.fullscreen'), 'true'),
                                 (('--ui.fullscreen', '--no-fullscreen'), 'false')):
            with self.subTest(args=args):
                self.assertEqual(self.chosen(record, *args)['ui.fullscreen'], fullscreen)
        # A saved VSync Off would permit tearing.
        values = self.chosen('N3S5 1920 1080 off windowed es off 4',
                             '--no-gpu.present_allow_tearing')
        self.assertEqual(values['gpu.present_allow_tearing'], 'false')
        # A negated permission holds the row too, so nothing is written.
        values = self.chosen(record, f'--no-{PRESENT_PERMISSION}')
        self.assertEqual(values['gpu.present_allow_tearing'], 'true')
        values, saved = self.change(record, 'vsync-previous', '--no-gpu.present_allow_tearing')
        self.assertEqual((values['after.gpu.present_allow_tearing'], saved), ('false', record))

    def test_without_the_presentation_setting_vsync_does_not_look_applied(self):
        record = 'N3S5 1920 1080 off fullscreen en on 4'
        self.assertFalse(self.boot(record)['row.vsync'].endswith('!'))
        probe = self.boot(record, variables={'N3_PROBE_UNPATCHED': '1'})
        if probe['gpu.present_allow_tearing'] != '<unregistered>':
            self.skipTest('this SDK has the presentation patch')
        for args in ((), ('--gpu.present_allow_tearing=false',),
                     ('--no-gpu.present_allow_tearing',),
                     (f'--{PRESENT_PERMISSION}=false',)):
            with self.subTest(args=args):
                values = self.boot(record, *args, variables={'N3_PROBE_UNPATCHED': '1'})
                self.assertEqual(values['gpu.present_allow_tearing'], '<unregistered>')
                self.assertTrue(values['row.vsync'].endswith(' !'), values['row.vsync'])

    def test_an_unsupported_language_reads_as_english(self):
        for option in ('--kernel.user_language=7', '--user_language=99', '--user_language=x'):
            with self.subTest(option=option):
                values = self.chosen('N3S5 1920 1080 off fullscreen es on 4', option)
                self.assertEqual(values['kernel.user_language'], '1')

    def test_a_permission_of_the_backend_holds_vsync(self):
        # Nothing is written, so the policy keeps the SDK's default.
        for given in ('true', 'false'):
            with self.subTest(given=given):
                values = self.chosen('N3S5 1920 1080 off fullscreen en on 4',
                                     f'--{PRESENT_PERMISSION}={given}')
                self.assertEqual(values['gpu.present_allow_tearing'], 'true')


if __name__ == '__main__':
    PROBE = Path(sys.argv.pop(1)).resolve()
    unittest.main()

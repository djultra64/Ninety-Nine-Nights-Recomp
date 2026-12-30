NINETY-NINE NIGHTS RECOMP
Package 0.2.0  |  Windows and Linux x86-64  |  djultra64

This is an experimental, unofficial PC port. Bring your own unmodified Xbox 360
disc image (.iso) or a complete extracted folder. The original game files and
default.xex are not included. Supported title ID 4D5307DB, media ID 5D48689C.

The new Vulkan renderer draws campaign battles on both platforms. It can
present intermediate frames while combat keeps its original update rate.

FIRST RUN

1. Install Python 3.11 or newer and a Vulkan driver. Allow at least 10 GiB of free disk space, plus room for caches.
   Connect a controller. Keep the original files in a separate folder.
2. On Windows, extract the entire ZIP to a writable folder and run N3.exe.
   Use a current Vulkan driver and the Microsoft Visual C++ x64 runtime.
   On Linux, make the AppImage executable and run it. For the tar.gz build,
   extract into a new writable folder and run ./N3. Use a current Vulkan driver,
   glibc 2.38 or newer and a libstdc++ providing GLIBCXX_3.4.32.
3. Select the ISO or the default.xex in your extracted folder. N3 verifies the
   files, makes a private copy and adds the Video menu to that copy. Start the
   same program next time. You do not need to select the disc again.

RECOMPLAUNCHER

In Easy Setup, choose your USA / Europe ISO or the folder containing default.xex
and data. Play opens the game directly. On the game's page, select Display mode
to override the in-game choice at launch or turn on Keyboard controls. Leave
both at their defaults to launch with the same options as before.

Open Saves and Settings shows your profile. Open Logs shows recent game logs.
Keep recompdata when upgrading. Video settings now include Draw distance.
Install Python 3.11 or newer before starting (python.exe on PATH on Windows,
python3 on Linux). The first launch prepares 36 maps from your local files.
Let it finish. Later launches reuse this cache.

PLAY

Combat follows the original 40 updates per second. Movies and menus use their
own timing. Choose Options > Video to change the picture. A star marks a change
that needs a restart. Try 720p with anti-aliasing off on slower graphics cards.

Optional launch arguments
  --keyboard      Enable keyboard input. Enter is Start, Space is A, L is X,
                  and W/A/S/D move the left stick.
  --windowed      Use a window for this session.
  --fullscreen    Use fullscreen for this session.
  --game=PATH     Choose the ISO, extracted folder or default.xex directly.
  --prepare       Import and exit. Use with --game=PATH on the first run.

SAVES AND UPDATES

Back up the user folder before updating. In a portable install it is inside
recompdata beside N3.exe or N3. Keep recompdata when you update. For a standalone
AppImage it is in $XDG_DATA_HOME/n3-recomp, normally ~/.local/share/n3-recomp.
RecompLauncher manages its own data folder. The game, cache and logs directories
are separate from user. Do not share your game files or personal save data.

This build has not been tested through every campaign. Report the build,
system, graphics driver, mission and steps to reproduce at
https://github.com/djultra64/Ninety-Nine-Nights-Recomp/issues

Source, build instructions and credits
https://github.com/djultra64/Ninety-Nine-Nights-Recomp
See LICENSE and THIRD_PARTY_NOTICES.md for the licensing terms.

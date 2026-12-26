<h1 align="center">
  <img src="docs/images/n3-recomp.png" alt="Ninety-Nine Nights Recomp" width="100%">
</h1>

<p align="center">
  Play the Xbox 360 version of <strong>Ninety-Nine Nights</strong> natively on Windows and Linux.<br>
  By <a href="https://github.com/djultra64"><strong>djultra64</strong></a> · <a href="https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/tag/v0.1.1">v0.1.1</a> · Experimental<br>
  <strong>Bring your own USA / Europe Xbox 360 copy (media ID <code>5D48689C</code>).</strong>
</p>

<p align="center">
  <a href="https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/download/v0.1.1/Ninety-Nine-Nights-Recomp-v0.1.1-windows-x64.zip"><img alt="Download for Windows x64 (ZIP)" src="https://img.shields.io/badge/Windows_x64-ZIP-22649b?style=for-the-badge"></a>
  <a href="https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/download/v0.1.1/Ninety-Nine-Nights-Recomp-v0.1.1-linux-x86_64.AppImage"><img alt="Download for Linux x86-64 (AppImage)" src="https://img.shields.io/badge/Linux-AppImage-9c3933?style=for-the-badge"></a>
  <a href="https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/download/v0.1.1/Ninety-Nine-Nights-Recomp-v0.1.1-linux-x86_64.tar.gz"><img alt="Download for Linux x86-64 (tar.gz)" src="https://img.shields.io/badge/Linux-tar.gz-875b25?style=for-the-badge"></a>
</p>

<p align="center">
  <a href="https://recomplauncher.com/game/ninety-nine-nights-recomp"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
</p>

<p align="center">
  <a href="#features">Features</a> · <a href="#how-to-play">How to play</a> · <a href="#recomplauncher">RecompLauncher</a> · <a href="#graphics">Graphics</a> · <a href="#controls">Controls</a> · <a href="#requirements-and-saves">Saves</a> · <a href="BUILDING.md">Build from source</a>
</p>

![Inphyy leads her troops into a crowded field as the first mission sets the objective to defeat 50 enemies.](docs/images/inphyy-opening-battle.png)

<p align="center"><em>Inphyy's opening battle, captured in the Linux build using Vulkan.</em></p>

## Features

- **Native PC builds.** The ReXGlue Xenos renderer uses Direct3D 12 on Windows and Vulkan on Linux.
- **Original combat timing.** The game targets 40 updates per second in battle. Menus and cutscenes follow their own timing.
- **In-game graphics menu.** Open **Options → Video** from the title screen or pause menu. Switch between fullscreen and windowed play, toggle VSync and adjust texture filtering up to 16×.
- **Four resolution presets.** Choose 720p, 1080p, 1440p or 4K. Smooth edges with FXAA or use supersampling at resolutions up to 1440p.
- **Controller and keyboard support.** Use a gamepad or enable [keyboard controls](#controls) for both sticks, the D-pad and the face buttons.
- **Five languages.** Choose English, French, German, Italian or Spanish in the original Options menu.
- **One-time setup.** Import an ISO or extracted folder. The port adds the Video menu to a local copy and leaves your original files untouched.
- **RecompLauncher integration.** Import your copy once, pick a display mode, enable keyboard controls and launch directly into the game. Save backups include your profile and settings.

## How to play

> [!IMPORTANT]
> Use an unmodified **USA / Europe** copy with title ID `4D5307DB` and media ID `5D48689C`. Allow **6 GiB** for installation, plus space for the graphics cache.

### Standalone

1. Download one build from the [latest release](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/latest) and launch it as shown below.
2. In the file picker, select your **`.iso`** or the **`default.xex`** inside your extracted game folder. Keep the complete `data` folder beside `default.xex`.
3. Wait for the import to finish. The game opens automatically. On later launches, start the same program to go straight to the game.

| Build | First launch |
| --- | --- |
| **Windows ZIP** | Extract the entire ZIP to a writable folder. Double-click **N3.exe** and keep the `runtime` folder beside it. |
| **Linux AppImage** | Open the file's properties, allow it to run as a program, then double-click the **AppImage**. |
| **Linux tar.gz** | Extract the archive into a writable folder and run **`./N3`** there. This version works without an AppImage mount. |

### RecompLauncher

1. Install [Ninety-Nine Nights Recomp by djultra64](https://recomplauncher.com/game/ninety-nine-nights-recomp). In **Easy Setup**, choose your ISO or the **folder** that contains `default.xex` and `data`.
2. On the game's page, leave **Display mode** on **Use in-game setting** or choose **Windowed** or **Fullscreen**. Turn on **Keyboard controls** to play without a gamepad.
3. Choose **Play** to go straight into the game. After an update, choose **Build Now** if prompted. N3 reuses your prepared files when they are complete.

**Open Saves and Settings** takes you to your profile. **Open Logs** takes you to recent game logs. The [RecompLauncher profile](recomplauncher.json) is included in the Windows ZIP, Linux AppImage and Linux tarball.

## Graphics

Open **Options → Video**. The default resolution is **1080p**. If large battles slow down, try **720p** with anti-aliasing **Off**.

- **Change during play** — display mode, VSync and anisotropic filtering.
- **Restart to apply** — resolution, anti-aliasing and language. You’ll find **Language** on the main **Options** page.

A `*` marks a saved change that needs a restart. A `!` means the game couldn’t save or apply a setting.

<details>
<summary><strong>Internal resolution by preset</strong></summary>

The renderer works in whole multiples of 720p. For the 1080p preset, it renders at 2560 × 1440 and scales down to 1920 × 1080. SSAA raises the internal resolution by one more step.

| Output | AA off or FXAA | SSAA |
| --- | ---: | ---: |
| 720p | 1280 × 720 | 2560 × 1440 |
| 1080p | 2560 × 1440 | 3840 × 2160 |
| 1440p | 2560 × 1440 | 3840 × 2160 |
| 4K | 3840 × 2160 | Unavailable |

In windowed mode, the window shrinks to fit the available desktop space. Use `--windowed` or `--fullscreen` to override the saved display mode for one session.

</details>

## Controls

Connect a gamepad before launch. For keyboard play, add `--keyboard` to your launch options. From the extracted folder, run `.\N3.exe --keyboard` in PowerShell or `./N3 --keyboard` on Linux.

| Xbox control | Keyboard | Xbox control | Keyboard |
| --- | --- | --- | --- |
| Left stick | <kbd>W</kbd> <kbd>A</kbd> <kbd>S</kbd> <kbd>D</kbd> | Right stick | Arrow keys |
| A | <kbd>Space</kbd> | B | <kbd>Backspace</kbd> |
| X | <kbd>L</kbd> | Y | <kbd>P</kbd> |
| Left bumper | <kbd>1</kbd> | Right bumper | <kbd>3</kbd> |
| Left trigger | <kbd>Q</kbd> | Right trigger | <kbd>E</kbd> |
| Left stick click | <kbd>F</kbd> | Right stick click | <kbd>K</kbd> |
| Start | <kbd>Enter</kbd> | Back | <kbd>Tab</kbd> |

Hold <kbd>Shift</kbd> and press an arrow key to use the D-pad.

## Requirements and saves

Use a 64-bit processor with **x86-64-v2** support and a current graphics driver.

| System | Requirements |
| --- | --- |
| Windows | Windows 10 version 1903 or newer, Direct3D 12 and the [Visual C++ x64 runtime](https://aka.ms/vs/17/release/vc_redist.x64.exe) |
| Linux | glibc 2.38 or newer, libstdc++ providing `GLIBCXX_3.4.32` and a Vulkan driver. Vulkan 1.3 is recommended. |

**Back up the `user` folder before updating.** It holds your saves and settings. Keep the entire `recompdata` folder when moving a portable installation to avoid importing the disc again.

| Installation | Saves and settings |
| --- | --- |
| Windows ZIP or Linux tar.gz | `recompdata/user/` beside the program |
| Standalone AppImage | `~/.local/share/n3-recomp/user/` or `$XDG_DATA_HOME/n3-recomp/user/` |
| RecompLauncher | Choose **Open Saves and Settings** on the game's page. |

## Compatibility and support

This release is **experimental**. Package 0.1.1 uses the same native binaries as 0.1.0. Inphyy’s opening mission has been played on Windows and Linux. Later missions and cutscenes may still have issues. The number of frames you see can drop below the combat update rate, particularly in windowed mode on Windows.

<details>
<summary><strong>Setup rejects my copy or the file picker doesn't open</strong></summary>

Check the [supported disc revision](config/supported-game.json). An extracted copy needs the original `default.xex` and the complete `data` directory. Patched executables and title updates can cause verification to fail.

You can supply the path directly. Replace the example path with your own.

**Windows PowerShell**

```powershell
.\N3.exe --game="D:\Games\Ninety-Nine Nights.iso"
```

**Linux**

```sh
./N3 --game="$HOME/Games/Ninety-Nine Nights"
```

Add `--prepare` to import the game and exit. See the [launch options](README.txt) for details.

</details>

[Report a problem](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/issues/new) with your version, operating system, GPU and driver, character, mission and steps to reproduce it. For a slowdown, include your Video settings and where it starts. Keep game files, saves and personal paths out of public reports.

## Building from source

[ReXGlue 0.15.0](https://github.com/rexglue/rexglue-sdk) translates the PowerPC executable from your disc into native PC code. The [build guide](BUILDING.md) covers both platforms. The player downloads already include the compiled translation, so you can play without Python, a compiler or the SDK.

The original executable, game assets, extracted shaders and generated game source files are excluded from the repository and downloads.

[Release history](CHANGELOG.md) · [SDK revisions and patches](config/rexglue-sdk.json) · [Third-party notices](THIRD_PARTY_NOTICES.md)

## Credits and licensing

Project by **[djultra64](https://github.com/djultra64)**. Thanks to the original *Ninety-Nine Nights* team and the contributors to ReXGlue, [Xenia](https://github.com/xenia-project/xenia) and [SDL](https://github.com/libsdl-org/SDL).

**AI disclosure.** AI assistants helped with code, debugging, packaging, documentation and the banner artwork. The gameplay screenshot comes from the running port.

The [BSD 3-Clause license](LICENSE) covers original project code. This unofficial project is independent of the original developers and publisher. The original game and trademarks belong to their respective owners.

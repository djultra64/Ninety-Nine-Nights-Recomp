# Ninety-Nine Nights Recomp

![Ninety-Nine Nights Recomp — a sword and a red banner above a battlefield at dusk](docs/images/n3-recomp.png)

[![Release](https://img.shields.io/github/v/release/djultra64/Ninety-Nine-Nights-Recomp?label=Download&color=9d3535)](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/latest)
![Status](https://img.shields.io/badge/status-experimental-b17a32)
![Platforms](https://img.shields.io/badge/PC-Windows%20%7C%20Linux-45454d)
[![ReXGlue](https://img.shields.io/badge/ReXGlue-0.15.0-505c73)](https://github.com/rexglue/rexglue-sdk)

**Version 0.1.0 · Project by [djultra64](https://github.com/djultra64)**

Play the Xbox 360 version of *Ninety-Nine Nights* natively on Windows and Linux. This unofficial static recompilation keeps the original **40 combat updates per second** and puts the new graphics controls in the game's own Options menu.

**Bring your own copy.** You need an unmodified Xbox 360 ISO or the complete extracted game folder. The supported disc has title ID `4D5307DB` and media ID `5D48689C`. No game files come with the download.

## How to play

| Download | Graphics | First launch |
| --- | --- | --- |
| [Windows x64 · ZIP](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/download/v0.1.0/Ninety-Nine-Nights-Recomp-v0.1.0-windows-x64.zip) | Direct3D 12 | Extract the whole ZIP and open **N3.exe**. |
| [Linux x86-64 · AppImage](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/download/v0.1.0/Ninety-Nine-Nights-Recomp-v0.1.0-linux-x86_64.AppImage) | Vulkan | Allow execution in the file's properties and open the AppImage. |
| [Linux x86-64 · tar.gz](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/download/v0.1.0/Ninety-Nine-Nights-Recomp-v0.1.0-linux-x86_64.tar.gz) | Vulkan | Extract into a new folder and run `./N3`. |

1. Connect a controller and start the program. Leave at least **6 GiB free** for the game, plus room for caches.
2. Select your ISO or the `default.xex` in your extracted folder. Keep the matching `data` folder beside it.
3. Let setup check the files and prepare a private copy. Your originals stay untouched. Next time, start the same program to play.

No Python, SDK installation or separate settings utility is needed to play. [All downloads, checksums and release notes](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/latest)

### RecompLauncher

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

The downloads include [RecompLauncher support](recomplauncher.json). In **Easy Setup**, choose the ISO or the folder containing `default.xex`, wait for setup to finish and choose **Play**. Use **Open Saves and Settings** to find your profile.

## Release status

**Experimental first release.** The opening mission has been played on both platforms. Full campaign compatibility, every controller configuration and every cutscene remain unverified. Frame delivery can vary with the GPU, display refresh rate and scene. Menus and movies have their own timing.

Please [report a problem](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/issues) with the release version, OS, GPU, driver, character, mission and steps to reproduce it. For performance reports, include the video settings and where the slowdown starts. Keep game files, private paths and saves out of public reports.

## Features

- Native Direct3D 12 on Windows and Vulkan on Linux through the ReXGlue Xenos renderer.
- 720p, 1080p, 1440p and 4K presets, windowed and fullscreen modes, VSync, FXAA, supersampling and texture filtering.
- English, French, German, Italian and Spanish in the in-game language menu.
- Local saves and a separate graphics cache. RecompLauncher backs up the profile without the game data.
- Native setup from disc images and extracted folders, including paths with spaces and non-English characters.

### Graphics and controls

Open **Options → Video**. Display mode, VSync and anisotropic filtering change immediately. Restart for resolution, anti-aliasing and language changes. A star marks a pending change. An exclamation mark means a setting could not be saved.

| Output preset | Internal rendering with AA off or FXAA | With SSAA |
| --- | --- | --- |
| 720p | 1280 × 720 | 2560 × 1440 |
| 1080p | 2560 × 1440 | 3840 × 2160 |
| 1440p | 2560 × 1440 | 3840 × 2160 |
| 4K | 3840 × 2160 | Unavailable |

The renderer scales in whole multiples of 720p. A window shrinks to fit the desktop when needed. For a lighter GPU workload, use 720p with AA off.

A controller is recommended. Add `--keyboard` for basic keyboard control. **Enter** starts or pauses, **Space** acts as A, **WASD** moves and **L** acts as X. Use `--windowed` or `--fullscreen` to override the display mode for one session.

## Requirements and saves

Use a 64-bit x86 CPU with x86-64-v2 support and a current graphics driver.

- **Windows** — Windows 10 version 1903 or later, Direct3D 12 and the [Visual C++ x64 runtime](https://aka.ms/vs/17/release/vc_redist.x64.exe).
- **Linux** — Vulkan 1.3 recommended, glibc 2.38 or newer and libstdc++ with `GLIBCXX_3.4.32`. Use the tar.gz build if the AppImage cannot mount.

Back up **user** before updating. Keep the existing data folder when replacing a portable build. Never extract a release over your original disc files.

| Install | Data folder |
| --- | --- |
| Windows ZIP or Linux tar.gz | `recompdata` beside the program |
| Standalone AppImage | `$XDG_DATA_HOME/n3-recomp` or `~/.local/share/n3-recomp` |
| RecompLauncher | The folder assigned by RecompLauncher through `RECOMPLAUNCHER_DATA` |

The `user` subfolder contains saves and settings. `game` holds your prepared copy. `cache` contains rebuildable files and `logs` contains diagnostics. See the [quick reference](README.txt) for manual import and launch options.

## Building and contributing

[Build from source](BUILDING.md) · [Supported game](config/supported-game.json) · [SDK and patch revisions](config/rexglue-sdk.json) · [Release history](CHANGELOG.md)

This repository contains the host, native installer, menu transformations, project templates, SDK patches, packaging scripts and tests. The build translates your own verified executable locally. Binary releases include the compiled translation. The original executable, assets, extracted shaders and generated game sources stay out of the repository and downloads.

## AI disclosure

AI assistants contributed to analysis, implementation, debugging, builds, packaging, documentation and the original project artwork under the direction of **djultra64**.

## Credits and licensing

Project work by [djultra64](https://github.com/djultra64). Thanks to the original *Ninety-Nine Nights* team and the contributors to [ReXGlue](https://github.com/rexglue/rexglue-sdk), [Xenia](https://github.com/xenia-project/xenia) and [SDL](https://github.com/libsdl-org/SDL).

[BSD 3-Clause](LICENSE) covers original project code. [Third-party notices](THIRD_PARTY_NOTICES.md) cover the runtime components. The original game and trademarks belong to their respective owners. This unofficial project is independent of the original developers and publisher.

# Release history

## [0.2.2](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/tag/v0.2.2)

The new renderer takes ownership of the battlefield as the mission loads. A pause, a late frame or a HUD texture request no longer gives the original renderer permission to redraw that world. The interface and minimap still use the game's UI commands. GPU queries and memory writes can still run with world color output disabled.

**An illustrated loading screen.** The campaign setup screen now shows a panorama from your copy of the game. It follows your language setting, with a gold progress bar for the 36 maps. Windows and Linux include the preparation tools. Windows also includes the Visual C++ runtime.

## [0.2.1](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/tag/v0.2.1)

The Windows and Linux packages include a private Python runtime for campaign preparation. Windows also includes the Visual C++ runtime. No separate installation or PATH changes are required. Keep your existing game data and saves.

## [0.2.0](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/tag/v0.2.0)

**The biggest change in 0.2.0 is how Ninety-Nine Nights draws a battle.** The previous PC builds translated the Xbox 360 graphics commands for each frame. Now a dedicated Vulkan renderer builds the battlefield on Windows and Linux from terrain, characters, formations and effects prepared from your own disc.

When a charge fills the screen, the renderer follows the positions and poses of the troops between game updates. Combat still advances at **40 updates per second**. The renderer can draw intermediate frames for smoother movement on faster displays, without speeding up attacks or enemy AI. The original graphics path still draws parts of the interface. After two consecutive Vulkan presentations of the same battle, the game can skip the original world draw. It can resume that work during transitions, after a gap of 100 ms or more, or when the interface needs the original scene image. This decision is made frame by frame.

### What to look for

- **Longer views across the battlefield.** Try **Options → Video → Draw distance** at 1.5× or 2×. It changes visible detail and distant scenery while keeping encounter triggers intact. Start at 1× on handhelds.
- **A more consistent minimap.** Terrain and markers now share one automatically sized view across both map formats.
- **Cinematics and pickups.** Adjusted depth of field and the edges of the black bars. Added the 3D models for dropped inventory items alongside their particles.
- **Steam on Linux.** Improved controller detection when launching through Steam. Steam Deck defaults to 720p.

### Before you play

1. Install a current **Vulkan driver** and **Python 3.11 or newer** for campaign preparation. On Windows, make sure `python.exe` is on PATH. On Linux, make sure `python3` is available.
2. Back up your `user` folder. Keep `recompdata` when upgrading. A complete 0.1.1 installation can update the Video menu without another disc import.
3. For a fresh install, allow **10 GiB** plus room for graphics caches. Bring your own unmodified USA / Europe Xbox 360 copy (title ID `4D5307DB`, media ID `5D48689C`). Easy Setup accepts an ISO or the extracted game folder.
4. Let the first launch finish preparing **36 maps**. Later launches reuse the local cache.

**Experimental release.** Frame rate varies with GPU, resolution and battle size. The full campaign has not been playtested on every device. If you see a rendering issue, please include the character, mission, graphics settings and GPU in your report.

## [0.1.1](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/tag/v0.1.1)

RecompLauncher can now choose how the game opens on Windows and Linux.

- Choose **Windowed**, **Fullscreen** or **Use in-game setting** on the game's page.
- Turn on **Keyboard controls** without editing launch arguments.
- See the supported Xbox 360 edition in Easy Setup and the requirements for your system. Vulkan 1.3 is recommended on Linux.
- Press **Play** to go straight into the game after setup. An update reuses a complete installation.

This experimental package keeps the native executables and libraries from 0.1.0. Save locations, in-game settings and the original 40 combat updates per second are unchanged.

## [0.1.0](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/tag/v0.1.0)

First experimental public release for Windows and Linux.

- Added a native player entry point and one-time setup from an Xbox 360 ISO or extracted folder.
- Integrated RecompLauncher Easy Setup, portable profiles and separate save, log and cache folders.
- Preserved the game's 40 combat updates per second with separate pacing for menus and movies.
- Added video options to the original menu and a choice of five languages.
- Packaged the Direct3D 12 and Vulkan runtimes using ReXGlue 0.15.0, including the SDL event wakeup fixes.

The opening mission has been played on both systems. Full campaign compatibility remains unverified. The game requires the player's own matching Xbox 360 copy.

# Release history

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

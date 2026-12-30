# Third-party notices

Ninety-Nine Nights Recomp is an unofficial project by [djultra64](https://github.com/djultra64).
The [BSD 3-Clause license](LICENSE) covers original project code. Third-party work
retains its own copyrights and licenses. Ninety-Nine Nights, its characters, names,
trademarks and original game materials belong to their respective owners. This project
has no affiliation with or endorsement from the original developers or publisher.

## Runtime and build tools

- [ReXGlue 0.15.0](https://github.com/rexglue/rexglue-sdk/tree/0a5135fadf3befbf7782a7417cef68c730c5b443)
  provides the PowerPC recompilation toolkit and runtime. It incorporates work from
  [Xenia](https://github.com/xenia-project/xenia). The runtime uses the SDK's BSD
  3-Clause license. The repository records the exact [revisions and local patches](config/rexglue-sdk.json).
- [SDL 3](https://github.com/libsdl-org/SDL) provides windowing, sound and controller
  support under the zlib license. This build includes the two SDL event wakeup patches
  in the patches directory.
- Stephan Brumme's [SHA-256 implementation](https://create.stephan-brumme.com/hash-library/)
  verifies files locally. See [the zlib license](third_party/sha256/LICENSE).
- Player downloads include the SDK notices in `licenses/REXGLUE-THIRD-PARTY.md`,
  copyright notices in `licenses/LICENSE` and the component licenses under `licenses/`.
  Some notices describe build tools or other platforms. The developer-only ReXGlue
  compiler includes a GPL PowerPC disassembler. Neither the compiler nor the
  disassembler is part of the player downloads.
- The Linux AppImage uses the [AppImage type 2 runtime](https://github.com/AppImage/type2-runtime).
  Run the AppImage with `--appimage-help` for its built-in notices.

## FFmpeg and libmspack

The SDK links selected [FFmpeg](https://ffmpeg.org/) components into rexkernel
and [libmspack](https://www.cabextract.org.uk/libmspack/) into rexfilesystem.
These components are used under the GNU Lesser General Public License, version
2.1 or later. The licenses are included in `licenses/FFmpeg/COPYING.LGPLv2.1`
and `licenses/libmspack/COPYING.LIB`. The FFmpeg build uses the SDK's configuration
and overlay with GPL, nonfree and version 3 components disabled.

The [v0.1.1 release](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/tag/v0.1.1)
includes a **runtime-source.tar.gz** archive with the corresponding library sources,
configuration, SDK build files and replacement instructions. The
[build guide](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/blob/v0.1.1/BUILDING.md)
explains how to rebuild and replace the two shared libraries independently of the game.
You may modify those components and reverse engineer the combined work to debug
your changes to the LGPL components.

## Game data

Building the host requires an original executable supplied locally by the player.
Player builds contain the compiled translation of game code. No disc image, original
Xbox executable, game assets, music, extracted shaders or generated game source files
are included. Setup verifies the player's own copy and prepares the menu resources
on that computer. The project license does not grant rights to the original game.

## Bundled campaign tools and Windows libraries

The packages include a private CPython distribution under `runtime/preparer/python`. See its accompanying license files for the Python Software Foundation license and third-party notices. Windows packages also include Microsoft Visual C++ runtime components, copyright Microsoft Corporation.

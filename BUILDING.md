# Building Ninety-Nine Nights Recomp

For a ready-to-play build, use [Releases](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/latest). The following instructions are for developers. Run commands from the root of a fresh checkout.

The native entry point and SDK build without game data. The translated host requires your own complete extracted Xbox 360 disc with `default.xex` and `data/`. The [supported executable](config/supported-game.json) has title ID `4D5307DB` and media ID `5D48689C`. The ISO digest in that file belongs to the optional developer import utility. Player setup instead verifies the files inside the disc, so different disc padding can work.

The [RecompLauncher profile](recomplauncher.json) identifies a verified USA / Europe disc image of 7,834,894,336 bytes with CRC32 `21747a13`. These are measurements from a project import that passed the file checks for media ID `5D48689C`. The launcher's match badge is optional. A different image size or CRC can still pass N3's content checks.

Keep the original in a separate directory. Use a short build path, preferably without spaces. All commands below keep generated sources, library installations and output archives in ignored directories. Never commit the contents of `local/` or upload it as a release.

## Prerequisites

- 64-bit x86, Git with submodule support, Python 3.11+, CMake 3.25+ and Ninja.
- Windows — use an x64 Visual Studio Developer PowerShell with the C++ build tools, Windows SDK and Clang 22+ on PATH.
- Linux — Clang and LLD 20+, Vulkan headers, X11 and Wayland development files and the audio and input dependencies used by SDL. The release was built on Ubuntu 24.04 with Clang 20.1.2. The following package list reproduces that build environment.

```sh
sudo apt-get update
sudo apt-get install --no-install-recommends \
  git ca-certificates python3 cmake ninja-build binutils pkg-config clang-20 lld-20 \
  g++-13 g++-14 libstdc++-13-dev libstdc++-14-dev libvulkan-dev libx11-dev \
  libx11-xcb-dev libxext-dev libxcursor-dev libxfixes-dev libxi-dev libxrandr-dev \
  libxss-dev libxtst-dev libxinerama-dev libxcb1-dev x11proto-dev libxrender-dev \
  libwayland-dev libwayland-bin wayland-protocols libxkbcommon-dev libdrm-dev \
  libgbm-dev libegl1-mesa-dev libasound2-dev libpulse-dev libpipewire-0.3-dev \
  libdbus-1-dev libsystemd-dev libudev-dev libglvnd-dev libdecor-0-dev \
  libxkbcommon-x11-dev libxcomposite-dev libxdamage-dev libgtk-3-dev zlib1g-dev glslang-tools
```

Install Vulkan headers, glslangValidator and Zlib development files. On Windows set VULKAN_SDK and make Zlib discoverable by CMake.

## 1. Get the pinned SDK

Run these Git commands on either platform. Use an empty destination. Keep the SDK at the pinned revision, with the submodules at their recorded commits.

```sh
git clone https://github.com/rexglue/rexglue-sdk.git local/sdk-src
git -C local/sdk-src checkout --detach 0a5135fadf3befbf7782a7417cef68c730c5b443
git -C local/sdk-src submodule update --init --recursive
```

Apply the [patches](config/rexglue-sdk.json) exactly once, in order. The two SDL patches apply inside the SDL submodule. The other eight apply at the SDK root. Use `python3` instead of `python` on Linux if needed.

```sh
python -c "import json, pathlib, subprocess; root = pathlib.Path.cwd(); sdk = root / 'local/sdk-src'; pin = json.loads((root / 'config/rexglue-sdk.json').read_text()); [subprocess.run(['git', '-C', sdk / p.get('submodule', ''), 'apply', root / p['path']], check=True) for p in pin['patches']]"
```

The receipt utility checks the SDK Git tree, submodule revisions, patch digests and installed files. Use a separate prefix for each build. Replacing a library or mixing headers from another SDK invalidates the receipt.

## 2. Build on Windows

Set `$game` to your extracted game folder. Stop if any native command returns a nonzero exit code.

```powershell
$game = 'D:\Games\N3-original'
$root = (Get-Location).Path
$sdk = "$root\local\sdk"
$flags = "-march=x86-64-v2 -ffile-prefix-map=$($root.Replace('\','/'))/local/sdk-src=rexglue-sdk"
cmake -S local/sdk-src -B local/sdk-build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ `
  "-DCMAKE_C_FLAGS=$flags" "-DCMAKE_CXX_FLAGS=$flags" `
  "-DCMAKE_INSTALL_PREFIX=$sdk" -DREXGLUE_BUILD_TESTS=OFF -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
cmake --build local/sdk-build --parallel 8
cmake --install local/sdk-build
python tools/sdk_receipt.py write --sdk $sdk --source local/sdk-src
python tools/sdk_receipt.py verify --sdk $sdk

cmake -S . -B local/entry -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++ `
  "-DN3_SDK=$sdk" -DBUILD_TESTING=OFF
cmake --build local/entry --target N3 --parallel 8
python tools/bootstrap_rexglue.py --game-root $game --sdk $sdk --destination local/host --fps60-control --fps60-sdk --vulkan-mission `
  --build --compiler (Get-Command clang++).Source --jobs 8
# Run from the x64 Developer PowerShell with the VC redist component installed.
./tools/install-win-python.ps1 -Standalone -RuntimeRoot out/win-runtime
python tools/package_release.py --embedded-python out/win-runtime/python `
  --vc-crt "$env:VCToolsRedistDir/x64/Microsoft.VC143.CRT" `
  --program local/entry/N3.exe --host local/host/out/build/n3_recomp.exe `
  --sdk $sdk --sdk-source local/sdk-src --output out/dist
```

The Windows package selects the Vulkan renderer, SDL and XInput. Extract the resulting ZIP into a separate writable directory before running it.

## 3. Build on Linux

Use Bash. The compiler path and GCC 13 header selection below match Ubuntu 24.04. Adjust them together on other distributions. Check that the SDL configuration enables both X11 and Wayland.

```bash
set -euo pipefail
game=/path/to/N3-original
sdk="$PWD/local/sdk"
export PATH="/usr/lib/llvm-20/bin:$PATH"
export CC=clang-20 CXX=clang++-20
export SOURCE_DATE_EPOCH=1797223496 TZ=UTC LC_ALL=C.UTF-8
flags="--gcc-install-dir=/usr/lib/gcc/x86_64-linux-gnu/13 -ffile-prefix-map=$PWD=n3"
sdk_flags="-march=x86-64-v2 $flags"
cmake -S local/sdk-src -B local/sdk-build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang-20 -DCMAKE_CXX_COMPILER=clang++-20 \
  "-DCMAKE_C_FLAGS=$sdk_flags" "-DCMAKE_CXX_FLAGS=$sdk_flags" \
  "-DCMAKE_INSTALL_PREFIX=$sdk" -DREXGLUE_BUILD_TESTS=OFF -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF
cmake --build local/sdk-build --parallel 8
cmake --install local/sdk-build
python3 tools/sdk_receipt.py write --sdk "$sdk" --source local/sdk-src
python3 tools/sdk_receipt.py verify --sdk "$sdk"

cmake -S . -B local/entry -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++-20 \
  "-DCMAKE_CXX_FLAGS=$sdk_flags" -DCMAKE_EXE_LINKER_FLAGS=--ld-path=/usr/bin/ld.lld-20 \
  "-DN3_SDK=$sdk" -DBUILD_TESTING=OFF
cmake --build local/entry --target N3 --parallel 8
CXXFLAGS="$flags" CFLAGS="$flags" python3 tools/bootstrap_rexglue.py \
  --game-root "$game" --sdk "$sdk" --destination local/host --fps60-control --fps60-sdk --vulkan-mission \
  --build --compiler /usr/bin/clang++-20 --jobs 8
python3 tools/package_release.py --program local/entry/N3 --host local/host/out/build/n3_recomp \
  --sdk "$sdk" --sdk-source local/sdk-src --output out/base --appdir out/N3.AppDir
bash tools/repackage-linux.sh out/N3.AppDir . /path/to/appimagetool /path/to/runtime-x86_64 out/dist
```

The first step builds an intermediate AppDir. Distribute only the final archives from `out/dist`. The second step adds a pinned standalone CPython build and checks its SHA-256 before generating both the tarball and AppImage. It requires [appimagetool](https://github.com/AppImage/appimagetool) and the [x86-64 type 2 runtime](https://github.com/AppImage/type2-runtime).

The release uses appimagetool build 370 (`11d54c9`) and runtime `fedfad5`. RecompLauncher unpacks the AppImage and runs `AppRun`. The script locates `N3` relative to itself, including when `APPIMAGE` is unset.

### RecompLauncher packaging

`tools/package_release.py` uses the CMake project version for download names. Package 0.2.1 uses the native binaries from 0.2.0. Windows packaging checks the embedded Python distribution against the pinned file hashes and places Visual C++ DLLs next to both executables.

The ZIP, tarball and AppDir all take `recomplauncher.json` from the repository root. Keep it next to `N3.exe` or `N3` and at `/recomplauncher.json` inside the AppImage. RecompLauncher resolves the versioned AppImage name to its unpacked `AppRun`. Both launch settings pass command-line flags only when selected.

With `RECOMPLAUNCHER=1`, N3 runs without a file picker. It uses `RECOMPLAUNCHER_DATA` for `game/`, `user/`, `logs/` and `cache/` on both platforms, including when Linux sets only `APPDIR` for the unpacked image. Easy Setup runs `--prepare --game=PATH` on import. After an update, `--prepare` alone checks the installed files and reports `progress 1 Already built` if they are current. Only `user/` is included in save backups.

## 4. Source and library replacement

The [runtime source download](https://github.com/djultra64/Ninety-Nine-Nights-Recomp/releases/download/v0.2.1/Ninety-Nine-Nights-Recomp-v0.2.1-runtime-source.tar.gz) contains the FFmpeg and libmspack library sources used here, the FFmpeg configuration and overlay, the SDK module sources, build rules and patches. Tests and sample media unrelated to these libraries are omitted. The regular repository contains the host and installer sources. Recreate the supplementary archive with `python tools/runtime_source.py --sdk-source local/sdk-src --output out/dist`.

To rebuild a modified library without the original game, follow step 1, then make changes in `local/sdk-src/thirdparty/FFmpeg` or `local/sdk-src/thirdparty/libmspack`. The corresponding subdirectories of `runtime-source/sdk/thirdparty/` supply the sources. Use the SDK configure and build commands for your OS above. Build and install the SDK only. A modified SDK is expected to differ from the official receipt.

With the game closed, back up the original library and replace the corresponding file under `runtime/` in an extracted player build.

| Component | Windows, from the SDK bin directory | Linux, from the SDK library directory |
| --- | --- | --- |
| FFmpeg | `rexkernel.dll` | `librexkernel.so` |
| libmspack | `rexfilesystem.dll` | `librexfilesystem.so` |

The Linux tarball is the simplest way to swap libraries. Keep the architecture, ABI and SDK revision consistent. See [third-party notices](THIRD_PARTY_NOTICES.md).

## Source layout

- `src/setup` implements disc and folder import, menu preparation, installation markers and launch.
- `src/recomp` and `src/settings` implement the host hooks, pacing, profiles and original-menu integration.
- `templates/rexglue-host` and `tools/bootstrap_rexglue.py` generate the private project under `local/host`.
- `tests` contains host fixtures and synthetic data. The CMake project enables CTest by default. No original game data is required for these fixtures.

For a development build, omit `-DBUILD_TESTING=OFF`, build all targets and use `ctest --test-dir local/entry --output-on-failure`. Use a new output directory when repackaging. The packaging tools deliberately refuse to overwrite existing archives.

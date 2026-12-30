"""Package a native build. No directory is recursively added to a player download."""
from __future__ import annotations

import argparse
import gzip
import hashlib
import os
from pathlib import Path
import re
import shutil
import sys
import tarfile
import time
import zipfile

if __package__:
    from . import sdk_receipt
else:
    import sdk_receipt

ROOT = Path(__file__).resolve().parents[1]
VERSION = re.search(r"project\(N3Recomp VERSION ([\d.]+) ", (ROOT / "CMakeLists.txt").read_text())[1]
DOCUMENTS = ("README.txt", "LICENSE", "THIRD_PARTY_NOTICES.md", "recomplauncher.json")
EPOCH = int(os.environ.get("SOURCE_DATE_EPOCH", "1797223496"))
MODULES = ("rexapp", "rexapu", "rexapu-sdl3", "rexbase", "rexfilesystem", "rexgpu", "rexhid",
           "rexhid-sdl3", "rexkernel", "rexppc", "rexui", "rexui-sdl3", "rexxam", "rexxbdm")
SDK_LEGAL = (
    "LICENSE", "FFmpeg/COPYING.LGPLv2.1", "FFmpeg/LICENSE.md", "ProggyFonts/LICENSE",
    "SDL3/LICENSE.txt", "Vulkan-Headers/Apache-2.0.txt", "Vulkan-Headers/LICENSE.md",
    "Vulkan-Headers/MIT.txt", "VulkanMemoryAllocator/LICENSE.txt", "cli11/LICENSE",
    "disasm/COPYING", "excrypt/LICENSE", "glslang/LICENSE.txt", "imgui/LICENSE.txt",
    "inja/LICENSE", "libmspack/COPYING.LIB", "nlohmann-json/LICENSE.MIT", "renderdoc/LICENSE",
    "simde/COPYING", "spdlog/LICENSE", "stb/LICENSE", "tlsf/LICENSE", "tomlplusplus/LICENSE",
    "tracy/LICENSE", "xxHash/LICENSE",
)
EXTRA_LEGAL = ("sha256/LICENSE", "REXGLUE-THIRD-PARTY.md", "disasm/rexglue-NOTICE.txt")
APP_FILES = ("AppRun", "n3-recomp.desktop", "n3-recomp.png")

SHADERS = (
    "cloud.frag", "cloud.vert", "cloud_compose.frag", "compose.frag", "compose.vert",
    "extras.frag", "extras.vert", "extras_volume.frag", "flare.frag", "flare.vert",
    "focus.frag", "glass.frag", "glass.vert", "glow.frag", "liquid.frag", "liquid.vert",
    "movie.frag", "ocean.frag", "orb.frag", "orb.vert", "output.frag", "ryvius.frag",
    "ryvius.vert", "scene.frag", "scene.vert", "screen.frag", "shadow.frag",
    "shadow.vert", "volume.frag", "water.frag",
)
PREPARER_MODULES = (
    "__init__", "animation", "army", "army_data", "assets", "campaign", "catalog",
    "cinema", "effect_meshes", "environment", "materials", "mission_report", "models",
    "particles", "player", "prepare", "props", "report", "rtm", "terrain", "trail", "troops",
)
RUNTIME_DATA = (
    *(f"shaders/{name}.spv" for name in SHADERS),
    "preparer/recipe", "preparer/run.py", "preparer/tools/__init__.py",
    *(f"preparer/tools/vulkan_scene/{name}.py" for name in PREPARER_MODULES),
)


def asset(suffix: str) -> str:
    return f"Ninety-Nine-Nights-Recomp-v{VERSION}-{suffix}"


def runtime_names(system: str) -> tuple[str, ...]:
    if system == "windows":
        libs = (*MODULES, "rexgpu-xenos-d3d12", "rexgpu-xenos-vulkan", "rexhid-xinput", "SDL3",
                "n3_mission_vulkan")
        return ("n3_recomp.exe", *(f"{lib}.dll" for lib in libs))
    if system == "linux":
        libs = (*MODULES, "rexgpu-xenos-vulkan", "n3_mission_vulkan")
        return ("n3_recomp", "libSDL3.so.0", *(f"lib{lib}.so" for lib in libs))
    raise ValueError(f"unsupported system: {system}")


def sdk_legal(system: str) -> tuple[str, ...]:
    if system == "windows":
        return (*SDK_LEGAL, "dxbc/LICENSE", "dxc/LICENSE.TXT")
    return SDK_LEGAL


def program_name(system: str) -> str:
    return "N3.exe" if system == "windows" else "N3"


def expected(system: str) -> set[str]:
    return {program_name(system), *DOCUMENTS,
            *("runtime/" + name for name in (*runtime_names(system), *RUNTIME_DATA)),
            *("licenses/" + name for name in (*sdk_legal(system), *EXTRA_LEGAL))}


def validate_name(name: str, system: str) -> None:
    if name not in expected(system):
        raise ValueError(f"unexpected package file: {name}")


def validate_binary(path: Path, system: str) -> None:
    with path.open("rb") as stream:
        block = stream.read(64)
        if len(block) == 64:
            if system == "windows" and block[:2] == b"MZ":
                stream.seek(int.from_bytes(block[60:64], "little"))
                if stream.read(6) == b"PE\0\0\x64\x86":
                    return
            elif (system == "linux" and block[:6] == b"\x7fELF\x02\x01"
                  and block[18:20] == b"\x3e\x00"):
                return
    raise ValueError(f"not a {system} x86-64 binary: {path}")


def validate_shader(path: Path) -> None:
    with path.open("rb") as stream:
        header = stream.read(20)
    if len(header) != 20 or header[:4] != b"\x03\x02\x23\x07" or path.stat().st_size % 4:
        raise ValueError(f"not a SPIR-V shader: {path}")


def digest(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def inventory(system: str, program: Path, host: Path, libs: Path, legal: Path) -> dict[str, Path]:
    files = {name: ROOT / name for name in DOCUMENTS}
    files[program_name(system)] = program
    for i, name in enumerate(runtime_names(system)):
        files["runtime/" + name] = host if i == 0 else libs / name
    for name in RUNTIME_DATA:
        files["runtime/" + name] = host.parent / name
    for name in (*sdk_legal(system), *EXTRA_LEGAL):
        files["licenses/" + name] = legal / name
    files["licenses/sha256/LICENSE"] = ROOT / "third_party/sha256/LICENSE"
    return files


def verify(files: dict[str, Path], system: str) -> None:
    difference = set(files) ^ expected(system)
    if difference:
        raise ValueError(f"package inventory differs: {sorted(difference)}")
    binaries = {program_name(system), *("runtime/" + name for name in runtime_names(system))}
    for name, path in files.items():
        if not path.is_file() or (
            name != "runtime/preparer/tools/__init__.py" and not path.stat().st_size
        ):
            raise ValueError(f"missing or empty file: {path}")
        if name in binaries:
            validate_binary(path, system)
        elif name.startswith("runtime/shaders/"):
            validate_shader(path)
        else:
            path.read_text(encoding="utf-8-sig")


def executable(name: str) -> bool:
    return name in ("N3", "AppRun") or (name.startswith("runtime/") and name.count("/") == 1)


def make_appdir(files: dict[str, Path], directory: Path) -> None:
    verify(files, "linux")
    directory.mkdir(parents=True, exist_ok=False)
    entries = {**files, **{name: ROOT / "packaging" / name for name in APP_FILES}}
    entries[".DirIcon"] = entries["n3-recomp.png"]
    for name, path in entries.items():
        dest = directory / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, dest)
        dest.chmod(0o755 if executable(name) else 0o644)
        os.utime(dest, (EPOCH, EPOCH))
    for path in [*directory.rglob("*"), directory]:
        if path.is_dir():
            path.chmod(0o755)
            os.utime(path, (EPOCH, EPOCH))


def windows_dependencies(python: Path, crt: Path) -> dict[str, Path]:
    result = {}
    for line in (ROOT / "config/windows-python.sha256").read_text().splitlines():
        checksum, name = line.split("  ")
        path = python / name
        if digest(path) != checksum:
            raise ValueError(f"unexpected embedded Python file: {name}")
        result["runtime/preparer/python/" + name] = path
    for name in ("msvcp140.dll", "msvcp140_2.dll", "msvcp140_atomic_wait.dll",
                 "vcruntime140.dll", "vcruntime140_1.dll"):
        path = crt / name
        validate_binary(path, "windows")
        result["runtime/" + name] = path
        if name in ("msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll"):
            result[name] = path
    return result


def pack(files: dict[str, Path], system: str, output: Path, *,
         python: Path | None = None, crt: Path | None = None) -> Path:
    verify(files, system)
    output.mkdir(parents=True, exist_ok=True)
    if system == "windows":
        if not python or not crt:
            raise ValueError("Windows packaging requires --embedded-python and --vc-crt")
        files = {**files, **windows_dependencies(python, crt)}
        dest = output / asset("windows-x64.zip")
        with zipfile.ZipFile(dest, "x") as archive:
            for name, path in sorted(files.items()):
                info = zipfile.ZipInfo(name, time.gmtime(EPOCH)[:6])
                info.create_system = 0
                info.external_attr = 0x20
                archive.writestr(info, path.read_bytes(), zipfile.ZIP_DEFLATED, 9)
    else:
        dest = output / asset("linux-x86_64.tar.gz")
        with dest.open("xb") as out, gzip.GzipFile(filename="", fileobj=out, mode="wb",
                                                   mtime=EPOCH) as compressed:
            with tarfile.open(fileobj=compressed, mode="w|", format=tarfile.USTAR_FORMAT) as archive:
                for name, path in sorted(files.items()):
                    info = tarfile.TarInfo(name)
                    info.mode = 0o755 if executable(name) else 0o644
                    info.mtime = EPOCH
                    info.size = path.stat().st_size
                    with path.open("rb") as stream:
                        archive.addfile(info, stream)
    print(f"{digest(dest)}  {dest.name}")
    return dest


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--program", type=Path, required=True, help="N3.exe or N3")
    parser.add_argument("--host", type=Path, required=True,
                        help="n3_recomp[.exe] beside the staged Open34c libraries, shaders and preparer")
    parser.add_argument("--sdk", type=Path, required=True, help="installed SDK prefix")
    parser.add_argument("--sdk-pin", type=Path, default=sdk_receipt.PIN_PATH,
                        help="SDK pin used to build the runtime cohort")
    parser.add_argument("--sdk-source", type=Path, required=True, help="patched SDK checkout")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--appdir", type=Path, help="also stage an AppDir on Linux")
    parser.add_argument("--embedded-python", type=Path, help="verified Windows CPython folder")
    parser.add_argument("--vc-crt", type=Path, help="x64 Microsoft.VC143.CRT redist folder")
    args = parser.parse_args()
    if sys.platform not in ("win32", "linux"):
        parser.error("only Windows and Linux x86-64 builds are supported")
    system = "windows" if sys.platform == "win32" else "linux"
    if args.appdir and system != "linux":
        parser.error("AppDir requires the Linux build")
    sdk = args.sdk.resolve()
    sdk_receipt.verify_receipt(sdk, sdk_receipt.load_pin(args.sdk_pin), sys.platform, args.sdk_pin.name)
    files = inventory(system, args.program, args.host, args.host.parent, sdk / "licenses")
    files["licenses/REXGLUE-THIRD-PARTY.md"] = args.sdk_source / "docs/site/pages/appendix/third-party.md"
    files["licenses/disasm/rexglue-NOTICE.txt"] = sdk / "bin/rexglue-NOTICE.txt"
    pack(files, system, args.output, python=args.embedded_python, crt=args.vc_crt)
    if args.appdir:
        make_appdir(files, args.appdir)


if __name__ == "__main__":
    main()

"""Build the corresponding-source download for the two replaceable LGPL components."""
from __future__ import annotations

import argparse
import gzip
from pathlib import Path
import subprocess
import tarfile

if __package__:
    from . import package_release as release, sdk_receipt
else:
    import package_release as release
    import sdk_receipt


def tracked(checkout: Path, *paths: str):
    data = subprocess.check_output(["git", "-C", str(checkout), "ls-files", "-z", "--", *paths])
    for name in data.decode("utf-8").split("\0"):
        if name:
            yield Path(name)


def sources(sdk: Path) -> dict[str, Path]:
    pin = sdk_receipt.load_pin()
    sdk_receipt.source_state(sdk, pin)
    files = {"BUILDING.md": release.ROOT / "BUILDING.md",
             "THIRD_PARTY_NOTICES.md": release.ROOT / "THIRD_PARTY_NOTICES.md",
             "LICENSE": release.ROOT / "LICENSE",
             "config/rexglue-sdk.json": release.ROOT / "config/rexglue-sdk.json"}
    for patch in pin["patches"]:
        files[patch["path"]] = release.ROOT / patch["path"]

    # Only the SDK's tracked build inputs. Keep local outputs and test media out.
    for path in tracked(sdk, "LICENSE", "CMakeLists.txt", "thirdparty/CMakeLists.txt",
                        "thirdparty/ffmpeg-overlay", "docs/site/pages/appendix/third-party.md",
                        "src/kernel", "src/filesystem", "cmake", "include/rex/kernel",
                        "include/rex/filesystem"):
        files["sdk/" + path.as_posix()] = sdk / path
    for name in ("FFmpeg", "libmspack"):
        project = sdk / "thirdparty" / name
        for path in tracked(project):
            if "tests" in path.parts or "test" in path.parts:
                continue
            if name == "libmspack" and len(path.parts) > 1 and path.parts[0] != "libmspack":
                continue
            if path.suffix.lower() in {".png", ".jpg", ".gif", ".ico", ".svg", ".pdf"}:
                continue
            if path.name in {".gitignore", ".gitattributes", ".mailmap"}:
                continue
            files["sdk/thirdparty/" + name + "/" + path.as_posix()] = project / path
    return files


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdk-source", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    files = sources(args.sdk_source.resolve())
    args.output.mkdir(parents=True, exist_ok=True)
    dest = args.output / release.asset("runtime-source.tar.gz")
    with dest.open("xb") as out, gzip.GzipFile(filename="", mode="wb", fileobj=out,
                                               mtime=release.EPOCH) as gz:
        with tarfile.open(fileobj=gz, mode="w|", format=tarfile.PAX_FORMAT) as archive:
            for name, path in sorted(files.items()):
                if (not path.is_file() or path.is_symlink()
                        or path.suffix.lower() in {".exe", ".dll", ".iso", ".xex", ".bin", ".zip",
                                                  ".so", ".cab", ".mp4", ".wav", ".mp3", ".pdb"}):
                    raise ValueError(f"unexpected item in source tree: {name}")
                info = tarfile.TarInfo("runtime-source/" + name)
                info.size = path.stat().st_size
                info.mode = 0o755 if path.suffix == ".sh" or path.name == "configure" else 0o644
                info.mtime = release.EPOCH
                with path.open("rb") as stream:
                    archive.addfile(info, stream)
    print(f"{release.digest(dest)}  {dest.name}")


if __name__ == "__main__":
    main()

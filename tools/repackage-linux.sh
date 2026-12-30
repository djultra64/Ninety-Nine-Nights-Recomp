#!/usr/bin/env bash
set -euo pipefail
if (( $# < 5 || $# > 6 )); then
  echo "Usage: $0 BASE_APPDIR DOCS_DIR APPIMAGETOOL TYPE2_RUNTIME OUTPUT_DIR [CACHED_PYTHON_ARCHIVE]" >&2
  exit 2
fi
export LC_ALL=C TZ=UTC ARCH=x86_64 SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-1797223496}
umask 022
base=$1 docs=$2 appimagetool=$3 runtime=$4 output=$5
script_dir=$(cd "$(dirname "$0")" && pwd)
version=$(sed -n 's/^project(N3Recomp VERSION \([0-9.]*\) .*/\1/p' "$docs/CMakeLists.txt")
test -n "$version"
name=Ninety-Nine-Nights-Recomp-v$version-linux-x86_64
mkdir -p "$output"
work=$(mktemp -d "$output/.package.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
cp -a "$base" "$work/N3.AppDir"
app="$work/N3.AppDir"
for doc in README.txt THIRD_PARTY_NOTICES.md recomplauncher.json; do
  cp "$docs/$doc" "$app/$doc"
done
if (( $# == 6 )); then
  "$script_dir/bundle-python-linux.sh" "$app/runtime/preparer" "$6"
else
  "$script_dir/bundle-python-linux.sh" "$app/runtime/preparer"
fi
tar -C "$app" --exclude=./AppRun --exclude=./n3-recomp.desktop --exclude=./n3-recomp.png \
  --sort=name --mtime="@$SOURCE_DATE_EPOCH" --owner=0 --group=0 --numeric-owner -cf - . |
  gzip -n > "$work/$name.tar.gz"
find "$app" -exec touch -h -d "@$SOURCE_DATE_EPOCH" {} +
"$appimagetool" -n --runtime-file "$runtime" --comp zstd \
  --mksquashfs-opt=-processors --mksquashfs-opt=2 --mksquashfs-opt=-no-xattrs \
  "$app" "$work/$name.AppImage"
for ext in tar.gz AppImage; do
  test ! -e "$output/$name.$ext"
done
mv "$work/$name.tar.gz" "$work/$name.AppImage" "$output/"

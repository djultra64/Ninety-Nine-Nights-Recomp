#!/usr/bin/env bash
set -euo pipefail
if (( $# < 1 || $# > 2 )); then
  echo "Usage: $0 PREPARER_DIR [CACHED_PYTHON_ARCHIVE]" >&2
  exit 2
fi
preparer=$1
test -f "$preparer/run.py"
asset=cpython-3.12.16+20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz
url="https://github.com/astral-sh/python-build-standalone/releases/download/20261215/$asset"
digest=482ab7e324d42b0701f9ae88a8a86e9591b84a9a89d69e91d760796474609aad
work=$(mktemp -d "$preparer/.python.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
archive=${2:-"$work/$asset"}
if (( $# == 1 )); then
  curl --fail --location --retry 3 --output "$archive" "$url"
fi
printf '%s  %s\n' "$digest" "$archive" | sha256sum --check
tar --extract --gzip --file "$archive" --directory "$work" --no-same-owner
test -x "$work/python/bin/python3"
test -s "$work/python/lib/python3.12/LICENSE.txt"
printf '%s\nSHA-256: %s\n' "$url" "$digest" > "$work/python/UPSTREAM.txt"
mv --no-clobber --no-target-directory "$work/python" "$preparer/python"
test ! -e "$work/python"

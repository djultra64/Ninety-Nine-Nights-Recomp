#!/usr/bin/env python3
"""Identify and verify an independently supplied Xbox 360 XEX executable."""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import struct
import sys

EXECUTION_INFO = 0x00040006
MAX_HEADERS = 4096
MAX_XEX_SIZE = 256 * 1024 * 1024
FIELDS = ("title_id", "media_id", "version", "base_version", "sha256")


class IdentityError(ValueError):
    pass


def read_bounded(path: Path) -> bytes:
    flags = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_BINARY", 0)
    with os.fdopen(os.open(path, flags), "rb") as stream:
        info = os.fstat(stream.fileno())
        if not stat.S_ISREG(info.st_mode) or info.st_size > MAX_XEX_SIZE:
            raise IdentityError("input must be a bounded regular file")
        data = stream.read(MAX_XEX_SIZE + 1)
        if len(data) > MAX_XEX_SIZE:
            raise IdentityError("XEX exceeds safety limit")
        return data


def inspect_xex(data: bytes) -> dict[str, str]:
    if len(data) > MAX_XEX_SIZE or len(data) < 24 or data[:4] != b"XEX2":
        raise IdentityError("not a supported XEX2 file or invalid size")
    count = struct.unpack_from(">I", data, 20)[0]
    end = 24 + count * 8
    if count > MAX_HEADERS or end > len(data):
        raise IdentityError("invalid optional-header table")
    offsets = []
    for pos in range(24, end, 8):
        key, value = struct.unpack_from(">II", data, pos)
        if key == EXECUTION_INFO:
            offsets.append(value)
    if len(offsets) != 1 or offsets[0] < end or offsets[0] + 24 > len(data):
        raise IdentityError("invalid or missing execution-info header")
    media, version, base, title = struct.unpack_from(">IIII", data, offsets[0])
    return {
        "title_id": f"{title:08X}",
        "media_id": f"{media:08X}",
        "version": f"{version:08X}",
        "base_version": f"{base:08X}",
        "sha256": hashlib.sha256(data).hexdigest(),
    }


def require_supported(data: bytes, expected: dict[str, str]) -> dict[str, str]:
    actual = inspect_xex(data)
    if any(field not in expected or actual[field] != expected[field] for field in FIELDS):
        raise IdentityError("unsupported executable identity or SHA-256")
    return actual


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xex", type=Path)
    parser.add_argument("--manifest", type=Path,
                        default=Path(__file__).resolve().parent.parent / "config/supported-game.json")
    args = parser.parse_args()
    try:
        expected = json.loads(args.manifest.read_text(encoding="utf-8"))
        if not isinstance(expected, dict):
            raise IdentityError("manifest must be a JSON object")
        actual = require_supported(read_bounded(args.xex), expected)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"verification failed: {exc}", file=sys.stderr)
        return 1
    print(json.dumps(actual, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

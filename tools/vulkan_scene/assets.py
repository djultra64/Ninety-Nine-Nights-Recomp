"""Read the player's mission archives into a private, in-memory catalogue."""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import struct
import zlib


def word(data: bytes, offset: int) -> int:
    return struct.unpack_from(">I", data, offset)[0]


def publish(complete: Path, destination: Path) -> None:
    """Give a finished file its name. Never replaces another."""
    if os.name == "nt":
        # A same-directory rename fails if the destination already exists on Windows.
        os.rename(complete, destination)
        return
    try:
        os.link(complete, destination)
    except FileExistsError:
        raise
    except OSError:  # exFAT and many network shares have no hard links.
        if destination.exists():
            raise FileExistsError(destination)
        os.replace(complete, destination)


class Archive:
    """Offsets in a resource pack are absolute, unlike effects in n3shaders.ccz."""

    def __init__(self, path: Path, *, identical: bool = False):
        limit = 128 << 20
        if not 2048 < path.stat().st_size <= limit:
            raise ValueError(f"Unexpected archive size in {path.name}")
        raw = path.read_bytes()
        self.sha256 = hashlib.sha256(raw).hexdigest()
        expected = word(raw, 0)
        if not 4 <= expected <= limit:
            raise ValueError(f"Unexpected expansion size in {path.name}")
        reader = zlib.decompressobj()
        self.data = reader.decompress(memoryview(raw)[2048:], expected + 1)
        if len(self.data) != expected or not reader.eof or any(reader.unused_data):
            raise ValueError(f"Invalid payload in {path.name}")
        self.index = {}
        entries = word(self.data, 0)
        end = 4 + entries * 268
        if not 1 <= entries <= 8192 or end > len(self.data):
            raise ValueError(f"Bad directory in {path.name}")
        for i in range(entries):
            key, _, offset, size = struct.unpack_from(">256sIII", self.data, 4 + i * 268)
            name = key.partition(b"\0")[0].decode("latin1").upper()
            if not name or offset < end or offset + size > expected:
                raise ValueError(f"Invalid entry {i} in {path.name}")
            if name in self.index:
                # Some shared archives repeat identical files. Do not let
                # any later entry silently replace a different table.
                if not identical or self[name] != self.data[offset:offset + size]:
                    raise ValueError(f"Ambiguous entry {i} in {path.name}")
                continue
            self.index[name] = offset, size

    def __contains__(self, name: str) -> bool:
        return name.upper() in self.index

    def __getitem__(self, name: str) -> bytes:
        start, size = self.index[name.upper()]
        return self.data[start:start + size]


def sections(level: bytes) -> list[int]:
    if level[:8] != b"FCM\0\0\0\0e" or word(level, 12) != 20:
        raise ValueError("Expected a version 101 map")
    offsets = list(struct.unpack_from(">20I", level, 16)) + [len(level)]
    if offsets[0] < 96 or any(a > b for a, b in zip(offsets, offsets[1:])):
        raise ValueError("Inconsistent map sections")
    return offsets


def spawn(level: bytes) -> tuple[float, float]:
    """Use the centre of Inphyy's authored start rectangle in VF_IN."""
    offsets = sections(level)
    group = offsets[8]
    count = word(level, group + 4)
    if group + 8 + 376 * count > offsets[9]:
        raise ValueError("Truncated actor groups")
    for i in range(count):
        base = group + 8 + 376 * i
        if level[base + 148:base + 155] == b"Inphyy\0":
            x0, z0, x1, z1 = struct.unpack_from(">4f", level, base + 12)
            return (x0 + x1) * .5, (z0 + z1) * .5
    raise ValueError("No Inphyy group in the selected scene")


def skin_records(catalog: bytes):
    """Yield (id, upper-case SKIN name, record) of a SKINLIST."""
    if len(catalog) != 4 + word(catalog, 0) * 184:
        raise ValueError("Unsupported skin catalogue")
    for pos in range(4, len(catalog), 184):
        record = catalog[pos:pos + 184]
        yield word(record, 0), record[4:68].partition(b"\0")[0].decode("latin1").upper(), record


def placed_rows(level: bytes):
    """Yield (skin id, position, angle, scale) of every map object, in file order."""
    offsets = sections(level)
    first = offsets[5]
    count = word(level, first)
    if first + 4 + count * 32 > offsets[6]:
        raise ValueError("Truncated map objects")
    for i in range(count):
        key, x, y, z, angle, sx, sy, sz = struct.unpack_from(
            ">Ifff4B", level, first + 4 + i * 32 + 8)
        yield key, (x, y, z), angle, (sx, sy, sz)


def named_rows(level: bytes) -> dict[int, bytes]:
    """Names that the map gives to some of its objects, by row."""
    offsets = sections(level)
    first = offsets[5] + 4 + 32 * word(level, offsets[5])
    count = word(level, first)
    if first + 8 + 132 * count > offsets[6] or (count and word(level, first + 4) != 128):
        raise ValueError("Truncated names of map objects")
    return {word(level, at): level[at + 4:at + 132].split(b"\0")[0]
            for at in range(first + 8, first + 8 + 132 * count, 132)}


def placements(level: bytes, catalog: bytes):
    names = {key: name for key, name, _ in skin_records(catalog)}
    for key, *place in placed_rows(level):
        yield names[key], *place

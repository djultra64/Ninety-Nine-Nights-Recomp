"""Read the FCM v101 terrain and billboard data used by the VF_IN scene spike."""

import math
import struct
from dataclasses import dataclass


_STEP = 200.0
_VERTEX = struct.Struct("<8fII")
_CELL = struct.Struct("<6I")
_BILLBOARD = struct.Struct(">8xI3f8x")
_INSTANCE = struct.Struct("<12f")


@dataclass(slots=True)
class Terrain:
    width: int
    height: int
    vertices: bytes
    indices: bytes
    tiles: list[str]
    blend: str
    atlas: str
    grass: bytes

    def height_at(self, x: float, z: float) -> float:
        """Sample the rendered triangle, clamping world coordinates at the edges."""
        u = min(max(x / _STEP, 0.0), self.width)
        v = min(max(z / _STEP, 0.0), self.height)
        col, row = min(int(u), self.width - 1), min(int(v), self.height - 1)
        dx, dz = u - col, v - row
        stride = self.width + 1
        i = row * stride + col

        def y(index: int) -> float:
            return struct.unpack_from("<f", self.vertices, index * _VERTEX.size + 4)[0]

        a, d = y(i), y(i + stride + 1)
        if dx >= dz:
            return a * (1 - dx) + y(i + 1) * (dx - dz) + d * dz
        return a * (1 - dz) + y(i + stride) * (dz - dx) + d * dx


def _sections(blob: bytes) -> list[memoryview]:
    if len(blob) < 96 or blob[:4] != b"FCM\0":
        raise ValueError("Invalid BSMAP header")
    version, _, count = struct.unpack_from(">3I", blob, 4)
    if version != 101 or count != 20:
        raise ValueError("Expected FCM v101 with 20 sections")
    offsets = (*struct.unpack_from(">20I", blob, 16), len(blob))
    if offsets[0] < 96 or any(a > b for a, b in zip(offsets, offsets[1:])):
        raise ValueError("Invalid BSMAP section offsets")
    view = memoryview(blob)
    return [view[a:b] for a, b in zip(offsets, offsets[1:])]


def _field(data: memoryview, pos: int, *, inclusive: bool) -> tuple[memoryview, int]:
    if pos + 4 > len(data):
        raise ValueError("Missing BSMAP field length")
    length = struct.unpack_from(">I", data, pos)[0]
    start = pos + 4
    end = (pos if inclusive else start) + length
    if not start <= end <= len(data):
        raise ValueError("Invalid BSMAP field length")
    return data[start:end], end


def _strings(light: memoryview) -> tuple[str, ...]:
    # The light settings give a payload length. The following strings include
    # their four-byte size word (0x820D19F0).
    _, pos = _field(light, 4, inclusive=False)
    names = []
    for _ in range(7):
        raw, pos = _field(light, pos, inclusive=True)
        names.append(bytes(raw).rstrip(b"\0").decode("ascii"))
    return tuple(names)


def environment_strings(blob: bytes) -> tuple[str, ...]:
    """The seven names after the light block, with their authored case.

    Known positions: 0 sky SKIN, 5 light map, 6 grass atlas (may be empty).
    """
    return _strings(_sections(blob)[9])


def _materials(sections: list[memoryview]) -> tuple[list[str], str, str]:
    names = []
    pos = 0
    for _ in range(6):
        raw, pos = _field(sections[0], pos, inclusive=False)
        names.append(bytes(raw).rstrip(b"\0").decode("ascii").upper())
    return names[:5], names[5], _strings(sections[9])[6].upper()


def _rectangles(bif: str, atlas: str) -> list[tuple[float, ...]]:
    # 0x820E3328 and 0x82275558 select an atlas by name and index its
    # records by the variant in the map. The BIF's leading ID is global.
    lines = [line.strip() for line in bif.lstrip("\ufeff").splitlines() if line.strip()]
    for i, line in enumerate(lines):
        if line.strip('"').casefold() != atlas.casefold() or i + 1 == len(lines):
            continue
        count = int(lines[i + 1])
        if count <= 0 or count > len(lines) - i - 2:
            raise ValueError("Invalid grass atlas count")
        rects = []
        for row in lines[i + 2:i + 2 + count]:
            fields = row.replace(",", " ").split()
            if len(fields) != 5 or not fields[0].isdigit():
                raise ValueError("Invalid grass atlas entry")
            u0, v0, u1, v1 = map(float, fields[1:])
            if not (0 <= u0 < u1 <= 1 and 0 <= v0 < v1 <= 1):
                raise ValueError("Invalid grass UV rectangle")
            rects.append((u0, v0, u1, v1))
        return rects
    raise ValueError(f"Grass atlas {atlas!r} is missing from BIF")


def _grass(data: memoryview, bif: str, atlas: str) -> bytes:
    if len(data) < 4:
        raise ValueError("Missing grass count")
    count = struct.unpack_from(">I", data)[0]
    if len(data) != 4 + count * _BILLBOARD.size:
        raise ValueError("Invalid grass array length")
    if not count:
        return b""
    rects = _rectangles(bif, atlas)
    result = bytearray(count * _INSTANCE.size)
    for i, (variant, x, y, z) in enumerate(_BILLBOARD.iter_unpack(data[4:])):
        if variant >= len(rects) or not math.isfinite(x + y + z):
            raise ValueError(f"Invalid grass instance {i}")
        # 0x820D089C keeps only variant and position. 0x820EE21C sets a
        # 110 by 90 quad. Billboard.fx uses X + Z before the wind clock.
        _INSTANCE.pack_into(result, i * _INSTANCE.size, x, y, z, 55.0,
                            *rects[variant], 90.0, (x + z) % math.tau, 1.0, variant)
    return bytes(result)


def load(blob: bytes, bif: str) -> Terrain:
    """Convert a decompressed BSMAP entry and BIF text into little-endian buffers."""
    sections = _sections(blob)
    tiles, blend, atlas = _materials(sections)
    if len(sections[1]) < 12:
        raise ValueError("Missing height grid")
    w, h = struct.unpack_from(">2I", sections[1])
    if not w or not h:
        raise ValueError("Empty height grid")
    stride = w + 1
    n = stride * (h + 1)
    for grid, size in zip(sections[1:4], (2, 4, 4)):
        if len(grid) != 12 + n * size or struct.unpack_from(">3I", grid) != (w, h, n * size):
            raise ValueError("Inconsistent terrain grid")
    heights = struct.unpack_from(f">{n}h", sections[1], 12)
    colors = struct.unpack_from(f">{n}I", sections[2], 12)
    additive = struct.unpack_from(f">{n}I", sections[3], 12)
    vertices = bytearray(n * _VERTEX.size)
    indices = bytearray(w * h * _CELL.size)
    for z in range(h + 1):
        for x in range(w + 1):
            i = z * stride + x
            # 0x822C22D0 uses one-sided differences on the map boundary.
            left, right = max(x - 1, 0), min(x + 1, w)
            back, front = max(z - 1, 0), min(z + 1, h)
            nx = (heights[z * stride + left] - heights[z * stride + right]) / ((right - left) * _STEP)
            nz = (heights[back * stride + x] - heights[front * stride + x]) / ((front - back) * _STEP)
            inv = 1.0 / math.sqrt(nx * nx + 4.0 + nz * nz)
            _VERTEX.pack_into(vertices, i * _VERTEX.size, x * _STEP, heights[i], z * _STEP,
                              nx * inv, 2.0 * inv, nz * inv, x / w, 1 - z / h, colors[i], additive[i])
            if x < w and z < h:
                # Full-resolution diagonal and winding from 0x822C0CD8.
                _CELL.pack_into(indices, (z * w + x) * _CELL.size,
                                i, i + stride + 1, i + 1, i, i + stride, i + stride + 1)
    return Terrain(w, h, bytes(vertices), bytes(indices), tiles, blend, atlas,
                   _grass(sections[17], bif, atlas))

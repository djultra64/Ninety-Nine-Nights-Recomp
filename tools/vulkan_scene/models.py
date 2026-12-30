"""Decode N3 BM geometry and the first SKIN material set for the scene prototype.

Positions and normals stay in model space (Y up). Palette indices address
Part.bone_names in file order. Match names to the animation skeleton before
skinning. Hair and cloth can have independent physics palettes.
"""

from dataclasses import dataclass
import math
import struct


@dataclass(frozen=True, slots=True)
class Material:
    effect: str                           # lower case, as in "ocean.fx"
    maps: tuple[str, ...]                 # every authored map, upper case
    params: dict[str, tuple[float, ...]]  # lower case name to its floats
    blend: int = 0                       # Authored draw marker, before validation by the consumer.
    opacity: float = 1.
    two_sided: bool = True
    layered: bool = False  # With blend, back faces and then front faces.

    @property
    def one_sided(self) -> bool:
        return not self.two_sided and not (self.blend and self.layered)


@dataclass(frozen=True, slots=True)
class Part:
    name: str
    texture: str
    vertices: bytes  # <8fII: position, normal, UV, white, 0
    indices: bytes   # triangle list of little-endian uint32
    bones: bytes     # <4H4f per vertex, empty for rigid meshes
    bone_names: tuple[str, ...] = ()
    parent: str = ""
    material: int = -1  # first SKIN material of the part, -1 without one
    reserved: bool = False  # authored placeholder with no material to draw
    one_sided: bool = False  # the game leaves out its back faces
    authored: Material | None = None  # the material itself
    texels: int = 0  # prepare.SOLID or VEILED, for one draw of a layered blend


class _Reader:
    def __init__(self, data: bytes):
        self.data = memoryview(data)
        self.at = 0

    def take(self, size: int) -> memoryview:
        start = self.at
        if size < 0 or start + size > len(self.data):
            raise ValueError(f"Invalid resource span at {start:#x} ({size} bytes)")
        self.at += size
        return self.data[start:self.at]

    def u32(self) -> int:
        return int.from_bytes(self.take(4), "big")

    def string(self) -> str:
        raw = self.take(self.u32())
        if not raw or raw[-1]:
            raise ValueError("Invalid length-prefixed model string")
        return bytes(raw[:-1]).decode("cp932", errors="replace")


# Floats per SKIN parameter. An unknown name has an unknown length.
_PARAMETERS = {
    **dict.fromkeys(("materialambient", "materialdiffuse", "materialspecular",
                     "uvanimation_position", "uvanimation_rotation", "uvanimation_scale"), 4),
    **dict.fromkeys(("specularpower", "reflectpower", "bumppower", "morph_weight",
                     "noisepower", "waterspeed"), 1),
}


def parse_skin(skin: bytes) -> tuple[str, list[Material]]:
    """Return the BM name and the first material set, with nothing left out."""
    r = _Reader(skin)
    r.u32()
    version = r.u32()
    mesh = r.string().upper()
    r.u32()  # material sets
    result = []
    for _ in range(r.u32()):
        effect = r.string().lower()
        maps = tuple(r.string().upper() for _ in range(r.u32()))
        params = {}
        for _ in range(r.u32()):
            key = r.string().lower()
            r.u32()
            count = _PARAMETERS.get(key)
            if count is None:
                raise ValueError(f"Unknown SKIN parameter {key!r}")
            params[key] = struct.unpack(f">{count}f", r.take(4 * count))
        tail = r.take(136)
        # Version 4100 opens with the blend marker, the opacity and the two flags that
        # 822C3410 compares with one. Nothing is known about the sides in the others.
        blend, opacity, sides, layers = struct.unpack_from(">IfII", tail) if version == 4100 else (0, 1., 1, 0)
        result.append(Material(effect, maps, params, blend, opacity, sides == 1, layers == 1))
    return mesh, result


def materials(skin: bytes) -> tuple[str, list[list[str]]]:
    """Return the BM name and, per material, its diffuse/specular/normal maps."""
    mesh, found = parse_skin(skin)
    result = []
    for material in found:
        # Bump effects order their maps as diffuse, specular, normal, cube.
        # The others have no normal map. Material records name the cube.
        maps = material.maps[:3 if material.effect.startswith("bump") else 2]
        if maps[1:] == ("",):  # The arrow of the target squad leaves its second map empty.
            maps = maps[:1]
        result.append([name for name in maps if not name.startswith("CUBEMAP")])
    return mesh, result


_FORMATS = {i: struct.Struct(">" + fmt) for i, fmt in
            ((1, "2f"), (2, "3f"), (3, "4f"), (6, "2H"), (7, "4H"))}
_VERTEX = struct.Struct("<8fII")
_INFLUENCES = struct.Struct("<4H4f")
_TRIANGLE = struct.Struct("<3I")
# A BM material record, and the offset of its first map name inside it. The
# name is empty in the reserved "booking" meshes of the placed objects.
_RECORD, _RECORD_MAP = 2128, 336


def _streams(r: _Reader, count: int) -> dict[int, tuple[int, struct.Struct, memoryview]]:
    streams = {}
    while True:
        fmt, usage, channel = r.u32(), r.u32(), r.u32()
        if (fmt, usage, channel) == (0, 0, 999):
            return streams
        layout = _FORMATS.get(fmt)
        if layout is None:
            raise ValueError(f"Unsupported BM stream format {fmt}")
        data = r.take(layout.size * count)
        # Secondary morph positions/normals are omitted for the base pose.
        if channel == 0 or usage == 2:
            streams[usage] = (channel, layout, data)


def _vertices(streams: dict, count: int) -> bytes:
    result = bytearray(_VERTEX.size * count)
    arrays = []
    for usage, fmt in ((0, 2), (3, 2), (5, 1)):
        if usage not in streams or streams[usage][1] != _FORMATS[fmt]:
            raise ValueError(f"Missing or invalid BM vertex stream {usage}")
        arrays.append(_FORMATS[fmt].iter_unpack(streams[usage][2]))
    for i, (position, normal, uv) in enumerate(zip(*arrays, strict=True)):
        _VERTEX.pack_into(result, i * _VERTEX.size, *position, *normal, *uv, 0xFFFFFFFF, 0)
    return bytes(result)


def _indices(r: _Reader, topology: int, size: int, vertices: int) -> bytes:
    if topology not in (3, 4):
        raise ValueError(f"Unsupported BM topology {topology}")
    # Lists store the primitive count. Strips store the full index count.
    count = size * 3 if topology == 3 else size
    ids = struct.unpack(f">{count}H", r.take(2 * count))
    if not ids or max(ids) >= vertices:
        raise ValueError("BM vertex index out of range")
    if topology == 3:
        return struct.pack(f"<{count}I", *ids)
    result = bytearray()
    for i in range(count - 2):
        a, b, c = ids[i:i + 3]
        if a == b or a == c or b == c:
            continue
        # Degenerate strip connectors still advance winding parity.
        if i & 1:
            a, b = b, a
        result.extend(_TRIANGLE.pack(a, b, c))
    return bytes(result)


def _bones(streams: dict, count: int, palette_size: int) -> bytes:
    if 2 not in streams:
        if palette_size or 1 in streams:
            raise ValueError("Missing BM blend indices")
        return b""
    channel, layout, raw = streams[2]
    n = channel // 10
    if channel not in (10, 20, 30, 40) or layout != _FORMATS[6 if n <= 2 else 7]:
        raise ValueError("Unsupported BM blend indices")
    if n > 1 and (1 not in streams or streams[1][1] != _FORMATS[n - 1]):
        raise ValueError("Missing or invalid BM weights")
    result = bytearray(_INFLUENCES.size * count)
    for i, ids in enumerate(layout.iter_unpack(raw)):
        if n == 1:
            weights = (1.0,)
        else:
            _, fmt, data = streams[1]
            weights = fmt.unpack_from(data, i * fmt.size)
        total = sum(weights)
        if not math.isfinite(total) or total <= 0 or min(weights) < 0:
            raise ValueError("Invalid BM weights")
        ids = ids[:n] + (0,) * (4 - n)
        if max(ids) >= palette_size:
            raise ValueError("BM palette index out of range")
        weights = tuple(w / total for w in weights) + (0.0,) * (4 - n)
        _INFLUENCES.pack_into(result, i * _INFLUENCES.size, *ids, *weights)
    return bytes(result)


def load(bm: bytes, skin: bytes) -> list[Part]:
    """Read only LOD 0. Input bytes are unpacked BM and SKIN archive entries."""
    r = _Reader(bm)
    header, magic, version, count, levels = (r.u32() for _ in range(5))
    if magic != 0x14AD or version != 15 or not count or not levels:
        raise ValueError("Unsupported BM header")
    r.take(header - 20)
    textures = [maps[0] if maps else "" for maps in materials(skin)[1]] if skin else []
    authored = parse_skin(skin)[1] if skin else []
    meshes = []
    for _ in range(count):
        length, kind, _, topology, vertices, size = (r.u32() for _ in range(6))
        r.take(length - 24)
        parent, name = r.string(), r.string()
        material_count = r.u32()
        records = r.take(material_count * _RECORD)
        mapped = sum(records[at] != 0 for at in range(_RECORD_MAP, len(records), _RECORD))
        streams = _streams(r, vertices)
        indices = _indices(r, topology, size, vertices)
        palette = tuple(r.string() for _ in range(r.u32())) if kind else ()
        meshes.append((name, material_count, mapped, _vertices(streams, vertices), indices,
                       _bones(streams, vertices, len(palette)), palette, parent))
    # A SKIN may list no entry for the records without a map. That is the case
    # when the BM has more records than the SKIN has materials and the mapped
    # ones match them exactly. Elsewhere, as in many effect models, a record
    # without a map does own an entry, so every record keeps its place.
    placeholders = (0 < len(textures) < sum(mesh[1] for mesh in meshes)
                    and len(textures) == sum(mesh[2] for mesh in meshes))
    material = 0
    parts = []
    for name, material_count, mapped, vertices, indices, bones, palette, parent in meshes:
        # Attachments and collision markers without a material do not consume
        # a SKIN entry. For example W3 has four helpers before its two meshes.
        taken = mapped if placeholders else material_count
        used = material if taken and material < len(textures) else -1
        texture = textures[used] if used >= 0 else ""
        material += taken
        parts.append(Part(name, texture, vertices, indices, bones, palette, parent, used,
                          not material_count or (placeholders and not mapped),
                          used >= 0 and authored[used].one_sided,
                          authored[used] if used >= 0 else None))
    return parts

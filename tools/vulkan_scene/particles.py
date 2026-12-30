"""Prepare the shared particle pack of the campaign from the private install.

particles.n3fx, little endian:
    8 bytes   magic b"N3FX0004", b"N3FX0003" or b"N3FX0002", see below
    u32       number of textures, 19 to 256
    u32       number of effects (BPF), 1 to 512
    per texture:
        64 bytes  ASCII upper case base name without extension, zero padded
        u32       length, then that many bytes of the .36T entry, unchanged
    per effect, in name order:
        64 bytes  ASCII upper case base name with .BPF, zero padded
        u32       number of children of the effect, 1 to 64
        u16       per child, in descriptor order: texture index, or 65535

N3FX0002 has no effect meshes and N3FX0003 adds them. N3FX0004 has the layout
of N3FX0003, but bit 15 of a child slot marks a child that reads screen history;
the other bits are its texture index. 65535 still means no texture. N3FX0004 is
written when at least one slot carries the bit.

N3FX0003 and N3FX0004 end with the rigid FXMeshFlat meshes, common to every
mission:
    u32       number of mesh textures, 1 to 128
    u32       number of geometries, 1 to 128
    u32       number of bindings, 1 to 192
    per mesh texture, in name order, as a texture above: 2D BC1 or BC3 only
    per geometry:
        u32       number of vertices V, 1 to 8192
        u32       number of indices I, 3 to 65535, a multiple of 3
        V times   <8fII: position, normal, UV, white, 0
        I times   u32, triangle list
    per binding, in (SKIN, BM, part) order, each key once:
        64 bytes  ASCII upper case SKIN name with .SKIN, zero padded
        64 bytes  ASCII upper case BM name with .BM, zero padded
        u32       part, its ordinal in the BM
        u32       geometry index
        u32       mesh texture index

The first 19 textures keep the slots of N3FX0001. The rest, 2D and volume, are
in name order. A child gets an index when it draws with the particle program
(version 12, history word zero, or one in a pack with meshes) and its texture is
in the pack. Only effects with such a child are listed. A history word above one
is an error. A texture that only history children name is left out, and
reported, when its header or mips are not a supported shape.

A pack with meshes and volumes also carries CLOUD_T2(2), RAINS and SNOWSTORM,
the area fog, rain and snow textures that the install keeps loose and compressed
under Fx. They are ordinary 2D textures: after the 19 fixed slots they sort by
name among all the others, so later texture indices move. Each effect child is
still resolved by its texture name and keeps its history bit, so the BPF rows
mean what they meant without them. Their entry is the 4096 byte header, with the
expanded length in both leading words as in a packed entry, followed by the
inflated texels. A pack that already has one of these names must hold those
exact bytes, and the texture is then carried once.

WAVES, TYWAVE and NOISE, which the full-screen effects sample and no BPF names,
are ordinary 2D textures too. A reader must accept a pack without them. NOISE
has a single channel in the install, and is widened to the 8888 format of WAVES.

The textures of _EXTRA, which the game draws from its own code, are ordinary ones
too, 2D and volume. A pack without some of them is valid: the reader leaves out the
elements that need them, and the result of this module lists them.

Blend, curves, material colour and every other parameter are not stored: the
guest draw decides them. A reader must accept any blend and reject what it
cannot draw.
"""

import argparse
import hashlib
import json
from pathlib import Path
import struct
from tempfile import NamedTemporaryFile
import zlib

from . import catalog
from .assets import Archive, publish
from .effect_meshes import RigidMeshes


_NONE = 0xFFFF
_HISTORY = 0x8000  # Slot bit of a child that reads screen history. Indices stay below it.
_MAX_TEXTURES, _MAX_EFFECTS, _MAX_CHILDREN = 256, 512, 64
# A 256x256x64 BC3 volume, the largest accepted, takes 4 MiB of tiled texels.
_MAX_ENTRY = 8 << 20
_KEY_BYTES = {0: 12, 1: 4, 2: 4, 3: 12, 4: 12}  # Payload of a curve key by type.
# This mission's pack holds the fixed textures that the common pack does not.
_FIXED_MISSION = "VF_IN"
# Slot order is the contract with the reader: name, side, descriptor format.
# Formats: 18 BC1, 19 BC2, 20 BC3.
_FIXED = (
    ("ATTACK_GLOW_T2", 256, 20), ("ATTACK_D001", 128, 20), ("FIREWORKS_T001", 64, 20),
    ("GLOW", 32, 18), ("HITCR_2N", 256, 20), ("HITCR_5N", 32, 19), ("CLOUD_018", 256, 20),
    ("CLOUD_017", 128, 20), ("GRASSWALK1_N", 128, 20), ("DUST4", 128, 20), ("DUST6", 256, 20),
    ("CLOUD_007", 256, 20), ("SLASH_LIGHTUD", 256, 20), ("SPARK", 128, 19),
    ("SLASH_LIGHT2UD2", 256, 20), ("CLOUD_001", 256, 20), ("HITCR_4N", 512, 18),
    ("HITCR_3N", 32, 20), ("HITROUND", 256, 20),
)
# Distortion of the two special mode blurs and noise of the dark vignette.
_SCREEN = ("WAVES", "TYWAVE", "NOISE")
# Ground marks, lens flare, light shafts, ribbons, sprites, stones, spark clouds and
# liquids of extra_draws.h, and the blade trails: those of each hero and the default one of the rest, with the
# normals that bend the background.
_EXTRA = (
    "GUARDIAN", "GUARDIANTARGET", "GLOW256", "SUN", "FLARE1", "FLARE2", "FLARE3", "FLARE4",
    "P_FR_SS00", "P_FR_SS01", "PL_SUN_M01", "PL_SUN_M02", "ARROWLINE", "TWIST_N", "TWIST_N2",
    "SOULTRAIL", "SOULGHOST", "SOULTWINKLE", "TRAIL", "C_LP_WM_CHIAN_FX",
    "WINDORBDUSTBILLBOARD", "WINDORBDUSTBILLBOARD2", "STONES16_N",
    "CLOUDPOINTSPRITE", "DIFFUSE4WATER", "SWIZZLE_VOL",
    "FX0080_SWORDTRAIL_X_01", "ASPHARR_SWORDTRAIL01", "ASPHARR_SWORDTRAIL02",
    "INPHYY_SWORDTRAIL01", "INPHYY_SWORDTRAIL02", "INPHYY_SWORDTRAIL03",
    "KLARRANN_SWORDTRAIL01", "KLARRANN_SWORDTRAIL02", "MYIFEE_SWORDTRAIL01",
    "MYIFEE_SWORDTRAIL02", "MYIFEE_SWORDTRAIL03", "DWINGVATT_SWORDTRAIL01",
    "DWINGVATT_SWORDTRAIL02", "DWINGVATT_SWORDTRAIL03",
    "FX0080_SWORDTRAIL_X_NORMALS", "ASPHARR_SWORDTRAIL_NORMALS", "INPHYY_SWORDTRAIL_NORMALS",
    "KLARRANN_SWORDTRAIL_NORMALS", "MYIFEE_SWORDTRAIL_NORMALS", "DWINGVATT_SWORDTRAIL_NORMALS",
)
# Loose weather textures: key, path under the data directory, expanded length and the
# six fetch words of the header. All are tiled 2D BC3: 512x512 at pitch 512, 64x64 at
# pitch 128 and 1024x512 at pitch 1024.
_WEATHER = (
    ("CLOUD_T2(2)", "Fx/cloud_t2(2).36t", 262144,
     (0x84000002, 0x54, 0x3FE1FF, 0xD10, 0, 0x200)),
    ("RAINS", "Fx/rains.36t", 16384, (0x81000002, 0x54, 0x7E03F, 0xD10, 0, 0x200)),
    ("SNOWSTORM", "Fx/snowstorm.36t", 524288, (0x88000002, 0x54, 0x3FE3FF, 0xD10, 0, 0x200)),
)


def _children(effect: str, data: bytes, history: bool) -> tuple:
    """(texture name, reads history) of each child eligible by its descriptor, else None.

    Children that read screen history are only eligible with history.
    """
    try:
        version, count = struct.unpack_from(">2I", data)
        if version not in (11, 12) or count > 1000:
            raise ValueError(f"version {version} with {count} children")
        at, result = 128, []
        for _ in range(count):
            texture = data[at:at + 260].partition(b"\0")[0].decode("latin1")
            at += 260
            word = None
            if version == 12:
                word, = struct.unpack_from(">I", data, at + 96)  # History word, child +104.
                if word > 1:
                    raise ValueError(f"unknown history word {word}")
                at += 100 + 252
            else:
                at += 92
            for _curve in range(3):  # Colour, alpha and scale.
                keys, = struct.unpack_from(">I", data, at)
                at += 4
                if keys > 5000:
                    raise ValueError("excessive curve")
                for _key in range(keys):
                    kind, = struct.unpack_from(">I", data, at)
                    at += 8 + _KEY_BYTES[kind]
            if version == 11:
                at += 256
            if at > len(data):
                raise ValueError("truncated child")
            child = None
            if word == 0 or (word == 1 and history):
                stem = texture.replace("\\", "/").rsplit("/", 1)[-1].upper()
                if not stem.endswith(".DDS"):
                    raise ValueError(f"unexpected texture name {texture!r}")
                child = stem.removesuffix(".DDS"), word == 1
            result.append(child)
    except (struct.error, KeyError, ValueError) as error:
        raise ValueError(f"Invalid effect {effect}: {error}") from error
    return tuple(result)


def _effects(archive: Archive, history: bool) -> dict:
    return {name: _children(name, archive[name], history) for name in archive.index
            if name.endswith(".BPF")}


def _collect(game: Path, sources: dict, rigid: RigidMeshes | None) -> tuple[dict, dict]:
    """Effects of every map of the catalogue and the bytes of the textures they name.

    With rigid, the same pass binds the effect meshes, fills their textures and
    takes the children that read screen history. Each pack is loaded once,
    tex_weapons apart. Besides the common packs, only the resource packs or one
    texture pack of one mission are kept at a time. The _EXTRA textures come from
    the packs that this opens, and one that none has is left out.
    """
    def load(filename):
        archive = Archive(game / "PackedResources" / filename, identical=True)
        sources[filename] = archive.sha256
        return archive

    missions = [mission.name for mission in catalog.missions(game)]
    if _FIXED_MISSION not in missions:
        raise ValueError(f"The catalogue does not list {_FIXED_MISSION}")
    history = rigid is not None
    common_pack = load("res_init.pak")
    common = _effects(common_pack, history)
    common_meshes = rigid.scan(common_pack, (common_pack,)) if rigid else set()
    if not rigid:
        common_pack = None
    shared = load("tex_init.pak")
    effects, textures = {}, {}
    for mission in missions:
        prefix = mission.lower()
        third = load(f"{prefix}_res3_res.pak")
        local = _effects(third, history)
        mesh_wanted = set(common_meshes)
        if rigid:
            # A third pack SKIN may use a BM of the second one.
            second = load(f"{prefix}_res2_res.pak")
            for owner in (second, third):
                mesh_wanted |= rigid.scan(owner, (second, third, common_pack))
        second = third = owner = None  # Release them before the texture packs.
        wanted = set()
        for name, children in (*common.items(), *local.items()):
            if effects.setdefault(name, children) != children:
                raise ValueError(f"Effect {name} of {mission} differs between packs")
            wanted.update(child[0] for child in children if child)
        if mission == _FIXED_MISSION:
            wanted.update(name for name, _, _ in _FIXED)
            wanted.update(_SCREEN)
        pending = {stem + ".36T": stem for stem in wanted}
        absent = set(mesh_wanted)  # Mesh textures not yet found for this mission.
        # The mission's own packs and the common one, in the order of the census.
        suffixes = ("res3_tex", "tex_init", "res2_tex", "res1_tex")
        if mesh_wanted:
            suffixes += ("char_tex", "tex_weapons")
        for suffix in suffixes:
            # A mesh name must agree between the packs of its two owners and
            # the common one, so those are read even when nothing is missing.
            if not pending and not absent and not (mesh_wanted
                                                   and suffix in ("tex_init", "res2_tex")):
                break
            if suffix == "tex_init":
                archive = shared
            else:
                filename = (f"{suffix}.pak" if suffix == "tex_weapons"
                            else f"{prefix}_{suffix}.pak")
                if suffix != "res3_tex" and not (game / "PackedResources" / filename).exists():
                    continue
                archive = None  # Release the previous mission pack first.
                archive = load(filename)
            for stem in _EXTRA if rigid else ():
                key = stem + ".36T"
                if key in archive and textures.setdefault(stem, data := archive[key]) != data:
                    raise ValueError(f"Texture {key} of {mission} differs between packs")
            for key in [key for key in pending if key in archive]:
                data = archive[key]
                if textures.setdefault(pending.pop(key), data) != data:
                    raise ValueError(f"Texture {key} of {mission} differs between packs")
            for stem in mesh_wanted:
                key = stem + ".36T"
                if key in archive:
                    data = archive[key]
                    if rigid.textures.setdefault(stem, data) != data:
                        raise ValueError(f"Mesh texture {key} of {mission} differs between packs")
                    absent.discard(stem)
        archive = None
        if pending:
            raise ValueError(f"Missing particle textures for {mission}: {sorted(pending)}")
        if absent:
            raise ValueError(f"Missing mesh textures for {mission}: {sorted(absent)}")
    return effects, textures


def _inspect(name: str, data: bytes) -> tuple[bool, str | None]:
    """Whether a texture is a volume, and why the pack cannot carry it, if so.

    A broken header is an error. A sound one outside the supported shapes is
    only left out, and reported.
    """
    if not 4096 < len(data) <= _MAX_ENTRY:
        raise ValueError(f"Unsupported size of particle texture {name}: {len(data)} bytes")
    texels, = struct.unpack_from(">I", data)
    fetch = struct.unpack_from(">6I", data, 24)
    if fetch[0] & 3 != 2 or texels > len(data) - 4096:
        raise ValueError(f"Invalid header of particle texture {name}")
    dimension, layout, stacked = fetch[5] >> 9 & 3, fetch[1] & 0x3F, fetch[1] >> 10 & 1
    if fetch[0] & 0x3FC or not fetch[0] >> 31 or fetch[1] >> 12:
        raise ValueError(f"Unsupported tiled layout of particle texture {name}")
    pitch = (fetch[0] >> 22 & 0x1FF) * 32
    if dimension == 1:
        if stacked or fetch[2] >> 26 or layout not in (6, 18, 19, 20):
            return False, f"2D, format {layout}, stacked or layered"
        width, height = (fetch[2] & 0x1FFF) + 1, (fetch[2] >> 13 & 0x1FFF) + 1
        side, block, endian, swizzle = (1, 4, 2, 0x60A) if layout == 6 else (
            4, 8 if layout == 18 else 16, 1, 0x688)
        tile = 32 * side
        base = ((pitch + tile - 1) // tile) * ((height + tile - 1) // tile) * 1024 * block
        if (pitch < width or texels < base or (fetch[1] >> 6 & 3) != endian
                or (fetch[3] & 0x7FFFF) != swizzle << 1
                or (fetch[5] & 0x800 and min(width, height) <= 16)):
            raise ValueError(f"Unexpected 2D particle texture layout of {name}")
        return False, None
    if dimension != 2:
        return False, f"texture dimension {dimension}"
    width, height = (fetch[2] & 0x7FF) + 1, (fetch[2] >> 11 & 0x7FF) + 1
    depth = (fetch[2] >> 22) + 1
    if layout == 2 and fetch == (0x82000002, 2, 0x7F8FF, 0x248, 0, 0x400):
        if texels != 256 * 256 * 4 or texels != len(data) - 4096:
            raise ValueError(f"Unexpected particle mask length for {name}")
        return True, None
    if (stacked or layout not in (18, 19, 20) or width != height
            or width not in (32, 64, 128, 256)
            or depth > 64):
        return True, f"volume {width}x{height}x{depth}, format {layout}"
    base = max(width, 128) ** 2 * ((depth + 3) // 4 * 4) // (2 if layout == 18 else 1)
    only_base = fetch[4:] == (0, 0x400) and texels == base
    levels = {(128, 2): 7, (128, 4): 7, (128, 8): 7, (64, 16): 6}.get((width, depth))
    with_mips = (layout == 20 and levels and fetch[4:] == (levels << 6, base | 0xC00)
                 and texels == base + 192 * 1024)
    if (pitch != max(width, 128) or texels != len(data) - 4096
            or fetch[1] != layout | 64 or (fetch[3] & 0x7FFFF) != 0x688 << 1
            or not (only_base or with_mips)):
        raise ValueError(f"Unexpected particle volume layout of {name}")
    return True, None


def _data_file(game: Path, relative: str) -> Path:
    """relative under game. Each component must match one entry, whatever its case."""
    path = game
    for part in relative.split("/"):
        matches = [entry for entry in path.iterdir() if entry.name.casefold() == part.casefold()]
        if not matches:
            raise FileNotFoundError(f"Missing data file {relative}")
        if len(matches) > 1:
            raise ValueError(f"Ambiguous data file {relative}: "
                             f"{sorted(entry.name for entry in matches)}")
        path = matches[0]
    return path


def _loose_texture(path: Path, name: str, size: int, fetch: tuple) -> tuple[bytes, str]:
    """The .36T entry of a loose compressed texture, and the SHA-256 of its file.

    The file keeps the 4096 byte header, whose first two words are the expanded and
    the compressed length, then one zlib stream padded with zeros to 2048 bytes.
    """
    with path.open("rb") as stream:
        raw = stream.read(_MAX_ENTRY + 1)
    if not 4096 < len(raw) <= _MAX_ENTRY:
        raise ValueError(f"Unsupported size of loose texture {name}: {len(raw)} bytes")
    expanded, packed = struct.unpack_from(">2I", raw)
    end = 4096 + packed
    if expanded != size or struct.unpack_from(">6I", raw, 24) != fetch:
        raise ValueError(f"Unexpected header of loose texture {name}")
    if len(raw) != (end + 2047) // 2048 * 2048 or any(raw[end:]):
        raise ValueError(f"Unexpected length or padding of loose texture {name}")
    inflater = zlib.decompressobj()
    try:
        # One byte of room beyond the size shows a stream that is too long.
        texels = inflater.decompress(raw[4096:end], size + 1)
    except zlib.error as error:
        raise ValueError(f"Invalid zlib stream of loose texture {name}: {error}") from error
    if (len(texels) != size or not inflater.eof or inflater.unused_data
            or inflater.unconsumed_tail):
        raise ValueError(f"Incomplete or excessive zlib stream of loose texture {name}")
    data = raw[:4] * 2 + raw[8:4096] + texels
    if _inspect(name, data) != (False, None):
        raise ValueError(f"Loose texture {name} is not a supported 2D texture")
    return data, hashlib.sha256(raw).hexdigest()


def _widen_noise(data: bytes) -> bytes:
    """NOISE, the only 2D texture here in format 2 (R8, read as RRR1), as format 6."""
    side, stored = 128, (0x81000002, 2, 0xFE07F, 0x1400, 0, 0x200)
    if len(data) != 4096 + side * side or struct.unpack_from(">6I", data, 24) != stored:
        raise ValueError("Unexpected layout of texture NOISE")

    def tiled(x: int, y: int, log2: int) -> int:
        """tiled_offset() of texture.cpp, with one texel per block."""
        offset = ((y // 32 * (side // 32) + x // 32) << 6 | (y & 14) << 2 | (x & 7)) << log2
        for at, count, value in ((4, 1, y & 1), (6, 2, ((x >> 3) + (y >> 2 & 2)) & 3),
                                 (11, 1, y >> 4 & 1)):
            low = (1 << at) - 1
            offset = (offset & ~low) << count | value << at | offset & low
        return offset

    texels = bytearray(4 * side * side)
    for y in range(side):
        for x in range(side):
            source, target = 4096 + tiled(x, y, 0), tiled(x, y, 2)
            texels[target:target + 4] = b"\xFF" + data[source:source + 1] * 3  # ARGB.
    fetch = struct.pack(">6I", stored[0], 0x86, stored[2], 0xC14, 0, 0x200)
    return (struct.pack(">2I", len(texels), len(texels)) + data[8:24] + fetch + data[48:4096]
            + texels)


def _name(value: str) -> bytes:
    if (not 0 < len(value) < 64 or not value.isascii() or not value.isprintable()
            or "/" in value or "\\" in value):
        raise ValueError(f"Invalid asset name {value!r}")
    return value.encode("ascii")


def _write_texture(out, name: str, data: bytes) -> None:
    out.write(struct.pack("<64sI", _name(name), len(data)))
    out.write(data)


def prepare_particles(game: Path, destination: Path, *, volumes: bool = True,
                      meshes: bool = True) -> dict:
    """Write particles.n3fx at destination, which must not exist yet.

    game is the installed game's data directory, the one campaign.py receives.
    Without volumes the pack only carries 2D textures, for a reader that does
    not draw the volume ones yet. Without meshes it is an N3FX0002 pack, which
    has no history children either. With both, the three loose weather textures of
    Fx are added. Every resource is validated before writing.
    """
    if destination.exists():
        raise FileExistsError(destination)
    sources = {}
    rigid = RigidMeshes() if meshes else None
    effects, textures = _collect(game, sources, rigid)
    textures["NOISE"] = _widen_noise(textures["NOISE"])
    for name, side, layout in _FIXED:
        data = textures[name]
        volume, reason = _inspect(name, data)
        fetch = struct.unpack_from(">6I", data, 24)
        found = (fetch[2] & 0x1FFF) + 1, (fetch[2] >> 13 & 0x1FFF) + 1, fetch[1] & 0x3F
        if volume or reason or found != (side, side, layout):
            raise ValueError(f"Unexpected particle texture {name}: width, height and format "
                             f"are {found}, expected {(side, side, layout)}")

    weather = {}
    if meshes and volumes:
        for name, source, size, words in _WEATHER:
            data, sources[source] = _loose_texture(_data_file(game, source), name, size, words)
            if textures.setdefault(name, data) != data:
                raise ValueError(f"A pack has another particle texture named {name}")
            weather[name] = {"source": source, "sha256": sources[source],
                             "width": (words[2] & 0x1FFF) + 1,
                             "height": (words[2] >> 13 & 0x1FFF) + 1,
                             "format": words[1] & 0x3F, "pitch": (words[0] >> 22 & 0x1FF) * 32,
                             "bytes": len(textures[name])}

    # Textures of normal children and of the fixed slots. A broken one stops the pack.
    required = {name for name, _, _ in _FIXED}
    required.update(child[0] for children in effects.values() for child in children
                    if child and not child[1])
    kept, rejected, omitted, carried = set(), {}, 0, 0
    for name, data in sorted(textures.items()):
        try:
            volume, reason = _inspect(name, data)
        except ValueError as error:
            if name in required:
                raise
            volume, reason = False, str(error)  # Doubtful, so its history children stay out.
        if reason:
            rejected[name] = reason
        elif volume and not volumes:
            omitted += 1
        else:
            kept.add(name)
            carried += volume
    fixed = [name for name, _, _ in _FIXED]
    order = fixed + sorted(kept.difference(fixed))
    index = {name: i for i, name in enumerate(order)}
    table, marked = [], 0
    for effect, children in sorted(effects.items()):
        row = []
        for child in children:
            slot = index.get(child[0], _NONE) if child else _NONE
            if slot != _NONE and child[1]:
                slot |= _HISTORY
                marked += 1
            row.append(slot)
        if any(i != _NONE for i in row):
            if len(row) > _MAX_CHILDREN:
                raise ValueError(f"Effect {effect} has {len(row)} children")
            table.append((effect, row))
    if len(order) > _MAX_TEXTURES or not 1 <= len(table) <= _MAX_EFFECTS:
        raise ValueError(f"Particle pack limits exceeded: {len(order)} textures, "
                         f"{len(table)} effects")
    if rigid:
        mesh_names, geometries, bindings = rigid.tables()
        for name in mesh_names:
            data = rigid.textures[name]
            volume, reason = _inspect(name, data)
            # The low six bits of the second fetch word are the format.
            if volume or reason or struct.unpack_from(">I", data, 28)[0] & 0x3F not in (18, 20):
                raise ValueError(f"Mesh texture {name} is not a 2D BC1 or BC3 texture")
    # History children are only collected with meshes, so a marked pack has them.
    magic = b"N3FX0004" if marked else b"N3FX0003" if rigid else b"N3FX0002"

    destination.parent.mkdir(parents=True, exist_ok=True)
    tmp = None
    try:
        with NamedTemporaryFile(dir=destination.parent, delete=False) as out:
            tmp = Path(out.name)
            out.write(struct.pack("<8sII", magic, len(order), len(table)))
            for name in order:
                _write_texture(out, name, textures[name])
            for effect, row in table:
                out.write(struct.pack(f"<64sI{len(row)}H", _name(effect), len(row), *row))
            if rigid:
                out.write(struct.pack("<III", len(mesh_names), len(geometries), len(bindings)))
                for name in mesh_names:
                    _write_texture(out, name, rigid.textures[name])
                for vertices, indices in geometries:
                    out.write(struct.pack("<II", len(vertices) // 40, len(indices) // 4))
                    out.write(vertices)
                    out.write(indices)
                for skin, bm, part, geometry, texture in bindings:
                    out.write(struct.pack("<64s64sIII", _name(skin), _name(bm), part,
                                          geometry, texture))
        # Never replaces an existing file, and publishes only a complete one.
        publish(tmp, destination)
    finally:
        if tmp is not None:
            tmp.unlink(missing_ok=True)
    with destination.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    receipt = "".join(f"{pack} {sha}\n" for pack, sha in sorted(sources.items()))
    result = {"sha256": digest, "bytes": destination.stat().st_size, "textures": len(order),
              "source_sha256": dict(sorted(sources.items())),
              "source_digest": hashlib.sha256(receipt.encode("ascii")).hexdigest(),
              "format": magic.decode("ascii"), "effects": len(table), "volumes": carried,
              "omitted_volumes": omitted, "rejected": rejected}
    if rigid:
        result.update(mesh_textures=len(mesh_names), mesh_geometry=len(geometries),
                      mesh_bindings=len(bindings))
    if marked:
        result["history_children"] = marked
    if weather:
        result["weather_textures"] = weather
    if rigid:
        result["missing_extras"] = [name for name in _EXTRA if name not in index]
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("data", type=Path, help="The installed game's data directory")
    parser.add_argument("destination", type=Path, help="New private particles.n3fx")
    parser.add_argument("--sin-volumen", action="store_false", dest="volumes",
                        help="Leave the volume textures out of the pack")
    parser.add_argument("--sin-mallas", action="store_false", dest="meshes",
                        help="Write N3FX0002, without effect meshes or history children")
    args = parser.parse_args()
    print(json.dumps(prepare_particles(args.data, args.destination, volumes=args.volumes,
                                       meshes=args.meshes), indent=2))

"""Place the soldiers that VF_IN creates active when the mission loads.

Read from the game: group records, counts, formation, facing, unit types, meshes,
materials and sockets. Local slots are x = column, z = forward.

Approximations, all limited to this scene spike:
- The game adds up to 50 units of random jitter per axis. Slots here are exact.
- How it picks a body, helmet and weapon per soldier is unknown. A hash of the
  group and slot spreads the listed variants the same way on every run.
- Bodies use the "_A" set, the one for the lowest unit levels.
- Archers only hold the bow. Their arrow and dagger share the right hand, and
  which one shows while standing is unknown.
- Guardians keep the type stored in the map. The player can replace it in game.
- Every soldier plays clip 0 (standing). The viewer staggers their phases.
"""

from __future__ import annotations

from collections import Counter
from dataclasses import dataclass
import hashlib
import math
import struct

from . import animation, models
from .assets import Archive, sections


@dataclass(frozen=True)
class UnitBatch:
    kind: int  # row of CHARDATA.SOX, counted from zero
    clip: animation.Clip  # one shared object per BA
    part: models.Part
    # Diffuse, then specular, then normal map when the material has one. Names
    # end in ".DDS" as in Part.texture. The archives store them as ".36T".
    textures: list[tuple[Archive, str]]
    slot: str  # bone that carries a rigid part, empty for skinned parts
    accessory: str  # "" or "_HAIR"
    instances: list[tuple[float, float, float, float]]  # x, y, z, yaw
    soldiers: list[tuple[int, int, int]]  # group, slot, type of each instance


@dataclass(frozen=True)
class _Piece:
    skins: tuple[str, ...]  # interchangeable variants
    slot: str = ""
    accessory: str = ""
    weapon: bool = False


@dataclass(frozen=True)
class _Unit:
    ba: str
    pieces: tuple[_Piece, ...]


def _names(pattern: str, count: int) -> tuple[str, ...]:
    return tuple(pattern.format(i) for i in range(1, count + 1))


# CHARDATA.SOX and partstable.txt, reduced to the types active in VF_IN.
_HEAD, _LEFT, _RIGHT = "Bip01 Head", "Dummy_WP_L", "Dummy_WP_R"
_SWORDS = _Piece(_names("C_LS_SL1_WS{}", 3), _RIGHT, weapon=True)
_UNITS = {
    7: _Unit("C_LS_HS.BA", (
        _Piece(_names("C_LS_SL1{}_A", 6)),
        _Piece(_names("C_LS_SL1_HM{}", 3), _HEAD), _SWORDS)),
    85: _Unit("C_LS_HS.BA", (
        _Piece(_names("C_LS_SL_EX1{}", 6)),
        _Piece(_names("C_LS_SL_EX1_HM{}", 3), _HEAD), _SWORDS)),
    13: _Unit("C_LS_HA.BA", (
        _Piece(_names("C_LS_SL4{}_A", 2)),
        _Piece(_names("C_LS_SL4_HM{}", 4), _HEAD),
        _Piece(_names("C_LS_AR1_WB{}", 2), _LEFT, weapon=True))),
    35: _Unit("C_LN_FR.BA", (
        _Piece(("C_LN_FR1",)),
        _Piece(("C_LN_FR1_HAIR",), accessory="_HAIR"),
        _Piece(("C_LN_FR_W1",), _RIGHT, weapon=True))),
}

_GROUP = 376


def _soldiers(level: bytes):
    """Yield (type, group, slot, x, z, yaw) for each active, non-player unit."""
    offsets = sections(level)
    start = offsets[8]
    version, count = struct.unpack_from(">2I", level, start)
    if version != 3 or start + 8 + _GROUP * count != offsets[9]:
        raise ValueError("Unsupported actor groups")
    for group in range(count):
        base = start + 8 + _GROUP * group

        def field(offset: int) -> int:
            return struct.unpack_from(">i", level, base + offset)[0]

        if (field(0), field(28), field(180)) != (24, 148, 192):
            raise ValueError(f"Unsupported layout in actor group {group}")
        # Classes 0 and 1 are player slots. Inactive groups wait for a trigger.
        if field(32) in (0, 1) or not field(88):
            continue
        types = [field(36 + 4 * i) for i in range(5)]
        types = types[:types.index(-1)] if -1 in types else types
        if len(types) > 1:
            raise ValueError(f"Mixed unit types in actor group {group}")
        leader = field(92)
        columns, rows = field(56), field(60)
        spacing = 500 if field(120) == -1 else field(120) * 100
        if columns < 1 or rows < 1 or columns * rows > 4096 or spacing <= 0:
            raise ValueError(f"Invalid formation in actor group {group}")

        slots = []
        if leader != -1:
            # The leader takes slot 0, one rank ahead of the front row.
            if field(116) not in (-1, 0):
                raise ValueError(f"Unsupported leader position in actor group {group}")
            alone = columns == rows == 1
            slots.append((leader, 0., 0. if alone else rows * spacing // 2 + spacing))
        for kind in types:
            slots += [(kind, (i % columns - (columns - 1) / 2) * spacing,
                       (i // columns - (rows - 1) / 2) * spacing)
                      for i in range(columns * rows)]

        x0, z0, x1, z1 = struct.unpack_from(">4f", level, base + 12)
        yaw = field(96) * math.pi / 4
        c, s = math.cos(yaw), math.sin(yaw)
        for slot, (kind, x, z) in enumerate(slots):
            yield (kind, group, slot, (x0 + x1) / 2 + x*c + z*s,
                   (z0 + z1) / 2 + z*c - x*s, yaw)


def _visible(source: Archive, images: Archive, name: str):
    """Load the textured parts of a SKIN. Collision and trail helpers have none."""
    skin = source[name + ".SKIN"]
    # EX1 skins share or rename their meshes, so the BM name is not the SKIN name.
    mesh, materials = models.materials(skin)
    parts = [part for part in models.load(source[mesh], skin) if part.texture]
    if len(parts) != len(materials) or not parts:
        raise ValueError(f"Parts and materials differ in {name}")
    result = []
    for part, maps in zip(parts, materials):
        if not maps or maps[0] != part.texture:
            raise ValueError(f"Unexpected diffuse map on {part.name}")
        for image in maps:
            if image.removesuffix(".DDS") + ".36T" not in images:
                raise ValueError(f"Missing texture {image} for {name}")
        result.append((part, [(images, image) for image in maps]))
    return result


def load(level: bytes, ground, actors: Archive, costumes: Archive,
         arms: Archive, metals: Archive) -> tuple[list[UnitBatch], dict[int, int]]:
    """Build one batch per visible part, with every soldier that wears it.

    actors/costumes are vf_in_char_res/tex, arms/metals are res/tex_weapons.
    A rigid part is local to its slot: use Clip.world() of that bone, because
    Clip.sample() also applies the inverse bind pose.
    """
    worn = {}
    counts = Counter()
    for kind, group, slot, x, z, yaw in _soldiers(level):
        if kind not in _UNITS:
            raise ValueError(f"Unsupported unit type {kind} in actor group {group}")
        counts[kind] += 1
        place = x, ground.height_at(x, z), z, yaw
        spread = hashlib.sha256(struct.pack(">2I", group, slot)).digest()
        for piece, value in zip(_UNITS[kind].pieces, spread):
            name = piece.skins[value % len(piece.skins)]
            worn.setdefault((kind, piece, name), []).append((place, (group, slot, kind)))

    clips, meshes, batches = {}, {}, []
    for (kind, piece, name), wearers in worn.items():
        ba = _UNITS[kind].ba
        if ba not in clips:
            clips[ba] = animation.load(actors[ba])
        clip = clips[ba]
        if piece.slot and piece.slot not in clip.names:
            raise ValueError(f"Missing socket {piece.slot} in {ba}")
        if name not in meshes:
            meshes[name] = _visible(*((arms, metals) if piece.weapon else (actors, costumes)), name)
        for part, textures in meshes[name]:
            if bool(part.bones) == bool(piece.slot):
                raise ValueError(f"Unexpected skinning on {part.name}")
            batches.append(UnitBatch(kind, clip, part, list(textures), piece.slot,
                                     piece.accessory, [place for place, _ in wearers],
                                     [soldier for _, soldier in wearers]))
    return batches, dict(counts)

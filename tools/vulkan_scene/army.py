"""Build one library of meshes per unit type that a mission can show.

Nothing is placed. The live game says which actors exist and their kind, and
the caller picks one variant of every piece for each of them.

A type is resolved completely before any batch, texture or skeleton is added.
A type that fails is reported in Army.skipped and the game draws it as usual.
A referenced file that the mission does not ship is reported in Army.warnings.

Read from the game: types, skeletons, meshes, materials and sockets.
Approximations:
- A body offers the "_A" set, or the unsuffixed one, and then its other colour
  sets up to "_D", all as choices of one piece. A listed attachment which ships
  only with colour suffixes is one piece with those choices. The first set
  comes first: the caller wears it unless the live SKIN says otherwise.
- Only weapons of PARTS_GROUP 1 are held. Projectiles are not held.
- A unit that changes job in battle keeps its kind and class and moves to the
  skeleton of the other job. Each such pair of SECOND_JOBS is one more type: the
  body and armour of the first job on the rig of the second. A class 3 archer
  holds its weapons of PARTS_GROUP 2 there, in place of those of group 1.
- The arrows of the class 3 archers and the catapult stone are types of their
  own, for shots in flight, added when a unit that shoots them is here. Other
  shots are left out, and so are their trails and effects.
- The sphere of Tyurru's water bomb is one more type of shot, added where the
  mission ships it and required when Tyurru is the player. Its only map is a
  cube map, passed on as stored: the reader draws its material.
- Cloth and hair follow body joints in the base batches. The five catalogued
  cloth pieces also carry indices into their own live physics palettes.
- The broken catapult is a type of its own, which only the live reader selects.
  Its bones move only with the game: the rig holds one identity pose. Other
  broken meshes are not drawn.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from functools import partial
from pathlib import Path
import re
import struct

from . import animation, army_data, models
from .materials import actor_material


MAX_PALETTE = 2048
MAX_PIECES = 32
MAX_VARIANTS = 64
MAX_POSES = 4096
# Synthetic kind -> rows of CHARDATA.SOX: the first job, whose meshes are worn,
# and its "Second Job Index", whose skeleton is used. The number of each pair is
# fixed, whether or not a mission has the ones before it.
SECOND_JOBS = {0x40000000 | number: pair for number, pair in enumerate(
    ((13, 7), (30, 28), (34, 84), (64, 62), (88, 85)), 1)}
_ARCHER = 3  # "unit type" of CHARDATA.SOX.
_IDENTITY = tuple(float(i // 4 == i % 4) for i in range(16))
# Limits of the mission layout, as campaign._write_scene checks them.
_MAX_RIGS = 32
_MAX_BATCHES = 4096
_MAX_IMAGES = 1024
# The catapult swaps its whole model for loose pieces. CHARDATA has no row for
# that state, so it gets a type that no actor of the game can report.
_BROKEN_BASE = 32
_BROKEN_KIND = 0x40000000 | _BROKEN_BASE
_BROKEN_SKIN = "C_DS_CAT_BR.SKIN"
_BROKEN_MESH = "C_DS_CAT_BR.BM"
_BROKEN_JOINTS = 14
# A shot in flight is an object of its own, drawn with the mesh of the SKIN that
# its shooter lists. The class of the type is the vtable of that object.
_SHOTS = (
    # kind, SKIN stem, vtable, unit class of the shooter
    (0x40010001, "C_LS_AR1_WA2", 0x82046B28, 3),
    (0x40010002, "C_DS_GB1_WA2", 0x82046B28, 3),
    (0x40010003, "C_DS_CAT_WS1", 0x82046C94, 4),  # Only kind 32 has class 4.
)
# The companion has a distinct controller and material on the same mesh.
RYVIUS = 0x40010005
_RYVIUS_CLASS = 0x820467F8
_VOLUMES = ("RYVIUSCORE.DDS", "RYVIUSLIGHT.DDS")
# The hero's code names the sphere of the water bomb, no parts table lists it.
_BOMB_KIND, _BOMB_STEM, _BOMB_VTABLE = 0x40010004, "WATERBOMBSPHERE", 0x82046D80
_BOMB_EFFECT, _BOMB_MAP = "waterglass.fx", "DEFAULT_REFLECTION.DDS"
_BOMB_SHAPE = (559, 960)  # Vertices and triangles of its one mesh.
_TYURRU = 1007  # "unit type" of CHARDATA.SOX.
# VigkVagk's throw creates a second graphic with a physics-driven root.
_THROW_KINDS = (0x40010006, 0x40010007, 0x40010008)
_THROW_CLASS = 0x82046C14
SHOT_KINDS = (*(kind for kind, *_ in _SHOTS), _BOMB_KIND, *_THROW_KINDS)
RIGID_KINDS = (*SHOT_KINDS, RYVIUS)
# Limits of one texture record in the scene reader.
_TEXTURE_BYTES = range(4096, (32 << 20) + 1)
_DATA_ERRORS = (ValueError, KeyError, IndexError, OverflowError, ZeroDivisionError, struct.error)
_BODY_JOINT = re.compile(rb"Bip01[ -~]*")
# The colour suffixes that the game appends to a SKIN name.
_COLOURS = ("_A", "_B", "_C", "_D")
_COLOUR = re.compile(r"_[A-D]\.SKIN$")

# The five single-level BM15 pieces checked against the RC3 model palette.
# CHARDATA kind -> SKIN -> (local joint counts in BM order, global joint count).
_CLOTH = {
    0: {"C_LP_KM1_MANTLE.SKIN": ((25, 33), 53)},
    3: {"C_LP_PM1_SHAWL.SKIN": ((22, 3), 22),
        "C_LP_PM1_SKIRT.SKIN": ((46, 31), 61)},
    4: {"C_LP_WM1_CHOTH.SKIN": ((49, 8), 49)},
    45: {"C_LN_CL_SKIRT.SKIN": ((33, 8), 33)},
}
_CLOTH_VERTEX = struct.Struct("<4H")


@dataclass(frozen=True)
class ClothPart:
    kind: int
    piece: int
    model: str
    skin: str
    joints: tuple[str, ...]
    # Absolute batch index, vertex count, four physical palette slots per vertex.
    batches: tuple[tuple[int, int, bytes], ...]


@dataclass
class Army:
    # kind, actor class, joints, rig index (rig 0 is the player), skeleton. The
    # broken type and the shots have no BA: their BM is named in that field.
    # A kind of SECOND_JOBS names the BA and the rig of its second job.
    types: list[tuple[int, int, int, int, str]]
    # batch index, kind, piece (0 is the body), variant, variants of the piece.
    bindings: list[tuple[int, int, int, int, int]]
    skipped: dict[int, str]
    warnings: list[str]
    # Only alternatives which produced actual draw batches, in precisely that order.
    skins: dict[int, list[list[str]]]
    # Broken types only: palette names in BM order, which is the order of the
    # live palette. For the reader to compare in private. Never drawn from.
    bones: dict[int, tuple[str, ...]] = field(default_factory=dict)
    cloth_parts: list[ClothPart] = field(default_factory=list)


@dataclass
class _SkinMeshes:
    model: str
    levels: int
    part_count: int
    meshes: list[tuple[models.Part, list[tuple[object, str]]]]


@dataclass
class _Mesh:
    part: models.Part
    textures: list[tuple[object, str]]  # archive, name ending in ".DDS"
    remap: dict[str, int] | None = None  # Skinned: palette name to clip joint.
    joint: int = 0  # Unskinned body mesh: the joint that carries it.


@dataclass
class _Type:
    kind: int
    actor_class: int
    skeleton: str
    clip: animation.Clip
    # Per piece: socket ("" follows the body) and the meshes of each variant.
    pieces: list[tuple[str, list[list[_Mesh]]]]
    skins: list[list[str]]
    # A breakable mesh left out of the pieces: SKIN name and loaded meshes.
    wreck: tuple[str, _SkinMeshes] | None = None
    # Single-choice cloth candidates by emitted piece ordinal.
    cloth: dict[int, tuple[str, _SkinMeshes]] = field(default_factory=dict)


@dataclass
class _Still:
    """A clip with one pose, every joint where the mesh was modelled."""

    bones: int
    fps: int
    frames: int = 1

    def world(self, time: float) -> list:
        return []

    def palette(self, world: list) -> list[tuple[float, ...]]:
        return [_IDENTITY] * self.bones


def _bodies(chars, row: dict, warn) -> list[tuple[str, bool]]:
    """Body SKINs in choice order, each with whether it is an extra colour."""
    skin = row["skin name"].upper()
    count = row["skin variation num"]
    if count < 1:
        raise ValueError(f"Invalid variation count for {skin}")
    numbered = re.compile(re.escape(skin) + r"([1-9][0-9]?)(_[A-D])?\.SKIN")
    sets: dict[str, dict[int, str]] = {}
    for entry in chars.index:
        match = numbered.fullmatch(entry)
        if match and int(match[1]) <= count:
            sets.setdefault(match[2] or "", {})[int(match[1])] = entry
    # "_A" replaces the unsuffixed set, the two are never offered together.
    order = ("_A" if "_A" in sets else "", *_COLOURS[1:])
    blocks = [sets[suffix] for suffix in order if suffix in sets]
    if not blocks:
        if skin + ".SKIN" in chars:
            return [(skin + ".SKIN", False)]
        raise ValueError(f"No body with or without a colour suffix for {skin}")
    absent = [i for i in range(1, count + 1) if i not in blocks[0]]
    if absent:
        warn(f"body variants {absent} of {skin} are not in char_res")
    return [(block[i], number > 0) for number, block in enumerate(blocks) for i in sorted(block)]


def _parts(name: str, source, images, cache: dict) -> _SkinMeshes:
    """Textured meshes of a SKIN with the maps of each one."""
    key = id(source), name
    if key not in cache:
        skin = source[name]
        mesh, materials = models.materials(skin)
        data = source[mesh]
        all_parts = models.load(data, skin)
        parts = [part for part in all_parts if part.texture]
        if [part.material for part in parts] != list(range(len(materials))) or not parts:
            raise ValueError(f"Meshes and materials differ in {name}")
        result = []
        for part, maps in zip(parts, materials):
            if not maps or maps[0] != part.texture:
                raise ValueError(f"Unexpected diffuse map in {name}")
            for image in maps:
                stored = image.removesuffix(".DDS") + ".36T"
                if stored not in images or len(images[stored]) not in _TEXTURE_BYTES:
                    raise ValueError(f"Missing or unusable texture {image} of {name}")
            if not part.vertices or not part.indices or len(part.indices) % 12:
                raise ValueError(f"Empty mesh in {name}")
            result.append((part, [(images, image) for image in maps]))
        cache[key] = _SkinMeshes(mesh, int.from_bytes(data[16:20], "big"),
                                 len(all_parts), result)
    return cache[key]


def _field(text: str) -> bytes:
    """One whole string of a physics file, lowercased: length, text and NUL."""
    value = text.encode("latin1", "replace") + b"\0"
    return (struct.pack(">I", len(value)) + value).lower()


def _remap(part: models.Part, clip: animation.Clip, name: str, chars,
           warn) -> dict[str, int] | None:
    """Match palette names to clip joints. Simulated joints follow a body joint.

    None means a broken-state mesh that hangs from no joint.
    """
    joints = {bone.casefold(): i for i, bone in enumerate(clip.names)}
    result = {n: joints[n.casefold()] for n in part.bone_names if n.casefold() in joints}
    missing = [n for n in part.bone_names if n.casefold() not in joints]
    if not missing:
        return result

    # The physics file of a cloth or hair mesh names the joint it hangs from.
    # A colour shares the file and the rules of its unsuffixed name, unless it
    # ships a file of its own.
    base = _COLOUR.sub(".SKIN", name)
    physics = name.removesuffix(".SKIN") + ".BIN"
    if physics not in chars:
        physics = base.removesuffix(".SKIN") + ".BIN"
    blob = chars[physics] if physics in chars else b""
    folded = blob.lower()
    for bone in missing:
        key = bone.casefold()
        if not key.startswith("b_ph") and key.encode("latin1", "replace") + b"\0" not in folded:
            raise ValueError(f"Unresolved bone {bone!r} in {name}")
    anchors = []
    for match in _BODY_JOINT.finditer(blob):
        anchor = match[0].decode("ascii").strip().casefold()
        if anchor in joints and anchor not in anchors:
            anchors.append(anchor)
    if not anchors:
        parent = part.parent.casefold()
        if parent in joints:
            warn(f"{name}: simulated bones follow the mesh parent {part.parent}")
            anchors = [parent]
        else:
            # Not every body joint is a Bip01 one. A beard hangs from a jaw.
            anchors = sorted((joint for joint in joints if _field(joint) in folded),
                             key=lambda joint: folded.index(_field(joint)))
    if not anchors:
        # The pieces of a breakable prop fall freely. They share no joint with
        # the skeleton and repeat the intact model, so they are not worn.
        if not base.endswith("_BR.SKIN") or _field("BreakableProp") not in folded:
            raise ValueError(f"No body joint for the simulated bones of {name}")
        warn(f"{name}: broken state of a breakable prop, not worn by the intact model")
        return None

    # Same split as the player's mantle in prepare.skinning.
    mantle = (base.endswith("_MANTLE.SKIN")
              and {"bip01 spine", "bip01 pelvis"} <= set(anchors)
              and any(n.casefold() == "b_ph_200" for n in missing))
    if len(anchors) > 1 and not mantle:
        warn(f"{name}: {len(anchors)} anchor joints, using {anchors[0]}")
    for bone in missing:
        if mantle:
            anchor = "bip01 spine" if bone.casefold() == "b_ph_200" else "bip01 pelvis"
        else:
            anchor = anchors[0]
        result[bone] = joints[anchor]
    return result


def _warn(warnings: list[str], label: str, text: str) -> None:
    message = f"{label}: {text}"
    if message not in warnings:
        warnings.append(message)


def _resolve(kind: int, row: dict, entries, sources, clips: dict, cache: dict,
             rate: int, warn, *, group: int = 1) -> _Type:
    chars, costumes, arms, metals = sources
    skeleton = army_data.resource_name(row["ani name"])
    if not skeleton.endswith(".BA") or len(skeleton) > 63:
        raise ValueError(f"Invalid skeleton name {skeleton!r}")
    if skeleton not in clips:
        clips[skeleton] = animation.load(chars[skeleton])
    clip = clips[skeleton]
    if not 1 <= round(clip.frames * rate / clip.fps) <= MAX_POSES:
        raise ValueError(f"Unsupported pose count in {skeleton}")
    bones = {name.casefold(): name for name in clip.names}
    if clip.oriented:
        warn(f"{skeleton}: stretch along rotated axes on {', '.join(clip.oriented)}; "
             "rest pose and sockets follow the file and are not compared with the game")

    # (socket, [(SKIN name, stored with the weapons, extra colour)]). The body
    # comes first and the rest keeps the order of the table, so piece numbers
    # are stable.
    wanted = [("", [(name, False, extra) for name, extra in _bodies(chars, row, warn)])]
    if entries is None:
        warn("no parts table entry, body only")
    for entry in entries or ():
        if entry.kind == 3 or (entry.kind == 2 and entry.group != group):
            continue
        listed = [(army_data.resource_name(path), path.lower().startswith("weapons"), False)
                  for path in entry.files if path.lower().endswith(".skin")]
        if not listed:
            continue
        if entry.kind not in (1, 2):
            raise ValueError(f"Unknown PARTS_TYPE {entry.kind}")
        if entry.socket.casefold() == "none":
            # Cloth and hair listed together are all worn at once.
            wanted += [("", [item]) for item in listed]
        else:
            # Files on one socket are interchangeable.
            wanted.append((entry.socket, listed))

    pieces, skins = [], []
    cloth_layouts = _CLOTH.get(kind, {})
    cloth = {}
    wreck = None
    for number, (socket, listed) in enumerate(wanted):
        if socket:
            if socket.casefold() not in bones:
                raise ValueError(f"Socket {socket!r} is not in {skeleton}")
            socket = bones[socket.casefold()]
        variants, names = [], []
        cloth_meshes = None
        broken = False
        for stored, weapon, extra in listed:
            order = [(arms, metals), (chars, costumes)]
            if not weapon:
                order.reverse()
            files = [stored]
            if not any(stored in source for source, _ in order):
                # Only colours of it are shipped: they are choices of this piece.
                stem = stored.removesuffix(".SKIN")
                files = [stem + suffix + ".SKIN" for suffix in _COLOURS
                         if any(stem + suffix + ".SKIN" in source for source, _ in order)]
                extra = True
                if not files:
                    warn(f"missing mesh {stored}")
            for name in files:
                found = next(pair for pair in order if name in pair[0])
                meshes = []
                try:
                    loaded = _parts(name, *found, cache)
                    for part, textures in loaded.meshes:
                        if socket:
                            if part.bones:
                                raise ValueError(f"Skinned mesh {name} on a rigid socket")
                            meshes.append(_Mesh(part, textures))
                        elif part.bones:
                            remap = _remap(part, clip, name, chars, warn)
                            if remap is None:
                                broken = True
                                wreck = name, loaded
                            else:
                                meshes.append(_Mesh(part, textures, remap))
                        else:
                            if part.parent.casefold() not in bones:
                                raise ValueError(f"Unresolved parent {part.parent!r} in {name}")
                            joint = clip.names.index(bones[part.parent.casefold()])
                            meshes.append(_Mesh(part, textures, joint=joint))
                except _DATA_ERRORS as error:
                    # A colour that cannot be drawn must not take the type with it.
                    if not extra:
                        raise
                    warn(f"{name}: colour left out, {error}")
                    continue
                if meshes:
                    variants.append(meshes)
                    names.append(name)
                    if name in cloth_layouts and found[0] is chars:
                        cloth_meshes = loaded
        if variants:
            piece = len(pieces)
            pieces.append((socket, variants))
            skins.append(names)
            # Single-choice SKINs are omitted from the V8 variant table below.
            if number:
                for skin, _, _ in listed:
                    if skin not in cloth_layouts:
                        continue
                    if names != [skin]:
                        warn(f"{skin}: live cloth omitted, expected one variant with the exact SKIN")
                    elif (socket or cloth_meshes is None or skin.removesuffix(".SKIN") + ".BIN" not in chars
                          or len(variants[0]) != len(cloth_meshes.meshes)
                          or any(mesh.remap is None for mesh in variants[0])):
                        warn(f"{skin}: live cloth omitted, expected skinned character meshes and a physics BIN")
                    else:
                        cloth[piece] = skin, cloth_meshes
        elif not number:
            raise ValueError("No body mesh")
        elif not broken:
            warn(f"piece without any mesh: {', '.join(item[0] for item in listed)}")
    if len(pieces) > MAX_PIECES or any(len(v) > MAX_VARIANTS for _, v in pieces):
        raise ValueError("Too many pieces or variants")
    # A child SKIN alone cannot distinguish two sockets carrying that file.
    # Include single-choice attachments in the collision check before omitting
    # their names. The body has a separate graphics ID and cannot conflict.
    counts = {}
    for names in skins[1:]:
        for name in names:
            counts[name] = counts.get(name, 0) + 1
    for piece, (skin, _) in list(cloth.items()):
        if counts[skin] != 1:
            warn(f"{skin}: live cloth omitted, the SKIN identifies multiple pieces")
            del cloth[piece]
    skins = [names if len(names) > 1 and (i == 0 or all(counts[n] == 1 for n in names)) else []
             for i, names in enumerate(skins)]
    return _Type(kind, row["unit type"], skeleton, clip, pieces, skins, wreck, cloth)


def _cloth_part(kind: int, piece: int, skin: str, loaded: _SkinMeshes,
                first_batch: int) -> ClothPart:
    from .prepare import BONES

    local_counts, joint_count = _CLOTH[kind][skin]
    if (loaded.model != skin.removesuffix(".SKIN") + ".BM" or loaded.levels != 1
            or loaded.part_count != 2 or len(loaded.meshes) != 2):
        raise ValueError("expected the catalogued BM with two drawn parts and one level")

    joints: dict[str, int] = {}
    batches = []
    for part_index, ((part, _), local_count) in enumerate(zip(loaded.meshes, local_counts, strict=True)):
        count = len(part.vertices) // 40
        if (not 0 < count <= 8192 or len(part.vertices) != 40 * count
                or len(part.bones) != BONES.size * count or len(part.bone_names) != local_count):
            raise ValueError("unexpected cloth submesh or vertex stream")

        # RC3 assigns slots by first occurrence in BM order and compares
        # names case-insensitively. These two draws include all BM parts.
        remap = []
        for name in part.bone_names:
            if (not 0 < len(name) < 64
                    or not all(" " <= char <= "~" and char not in "/\\" for char in name)):
                raise ValueError("invalid cloth joint name")
            remap.append(joints.setdefault(name.upper(), len(joints)))

        slots = bytearray(_CLOTH_VERTEX.size * count)
        for vertex, values in enumerate(BONES.iter_unpack(part.bones)):
            _CLOTH_VERTEX.pack_into(slots, vertex * _CLOTH_VERTEX.size,
                                    *(remap[index] for index in values[:4]))
        batches.append((first_batch + part_index, count, bytes(slots)))

    if len(joints) != joint_count:
        raise ValueError(f"expected {joint_count} distinct cloth joints")
    return ClothPart(kind, piece, loaded.model, skin, tuple(joints), tuple(batches))


def _maps(unit: _Type) -> set:
    """Every map that the meshes of a type use."""
    return {(id(source), image) for _, variants in unit.pieces for variant in variants
            for mesh in variant for source, image in mesh.textures}


def _images(batches: list) -> int:
    """Every image so far is used by a batch."""
    return 1 + max((i for batch in batches for i in batch.textures), default=-1)


def _check_bind(unit: _Type, own: animation.Clip) -> None:
    """Meshes modelled on their own skeleton must fit the borrowed one.

    Every joint that moves a vertex needs the same bind pose in both, or the
    armour would be drawn displaced without any other sign. Meshes on a socket
    are in the space of the socket and do not depend on it.
    """
    def binds(clip):
        # With the joints at identity the palette is the inverse bind pose.
        return {name.casefold(): matrix for name, matrix in
                zip(clip.names, clip.palette([_IDENTITY] * clip.bones), strict=True)}

    worn, borrowed = binds(own), binds(unit.clip)
    for socket, variants in unit.pieces:
        if socket:
            continue
        for mesh in (mesh for variant in variants for mesh in variant):
            for joint in {mesh.joint} if mesh.remap is None else set(mesh.remap.values()):
                name = unit.clip.names[joint]
                key = name.casefold()
                if key not in worn or any(abs(a - b) > .001
                                          for a, b in zip(worn[key], borrowed[key])):
                    raise ValueError(f"Armour does not fit: bind pose of {name} differs")


def _broken_mesh(unit: _Type) -> tuple[models.Part, list]:
    """The mesh of the broken catapult and its maps, if they fit the live contract.

    The game gives palette slot j to bone j of the model. One BM with one level,
    one mesh and distinct names keeps the vertex indices equal to those slots.
    """
    name, loaded = unit.wreck
    mesh = loaded.model
    if mesh != _BROKEN_MESH:
        raise ValueError(f"{name} does not use {_BROKEN_MESH}")
    if loaded.levels != 1 or loaded.part_count != 1:
        raise ValueError(f"{mesh} is not one mesh with one level")
    (part, textures), = loaded.meshes
    names = part.bone_names
    if not part.bones or len(names) != _BROKEN_JOINTS or len(set(names)) != len(names):
        raise ValueError(f"{mesh} does not have {_BROKEN_JOINTS} distinct bones")
    # Its maps must already belong to the intact model: no new image can push
    # the mission past its texture limit.
    if not {(id(source), image) for source, image in textures} <= _maps(unit):
        raise ValueError(f"{mesh} needs maps that the intact model does not use")
    return part, textures


def _lists(entries, skin: str) -> bool:
    return any(army_data.resource_name(path) == skin for entry in entries or () for path in entry.files)


def _shot_mesh(skin: str, arms, metals, cache: dict) -> tuple[models.Part, list]:
    """The one rigid textured mesh of a shot, from the SKIN of its own name."""
    mesh = skin.removesuffix(".SKIN") + ".BM"
    loaded = _parts(skin, arms, metals, cache)
    if loaded.model != mesh:
        raise ValueError(f"{skin} does not use {mesh}")
    if len(loaded.meshes) != 1 or loaded.meshes[0][0].bones:
        raise ValueError(f"{mesh} is not one rigid textured mesh")
    return loaded.meshes[0]


def _sphere_mesh(archive, companion: bool) -> tuple[models.Part, list]:
    """WaterBomb and Ryvius use the same sphere, each with its own material."""
    mesh = _BOMB_STEM + ".BM"
    skin = "RYVIUS.SKIN" if companion else _BOMB_STEM + ".SKIN"
    effect = "ryvius.fx" if companion else _BOMB_EFFECT
    images = (_BOMB_MAP, *_VOLUMES) if companion else (_BOMB_MAP,)
    meshes = archive("res2_res")
    maps = archive("res2_tex")
    declared, materials = models.parse_skin(meshes[skin])
    if declared != mesh or [(m.effect, m.maps) for m in materials] != [(effect, images)]:
        raise ValueError(f"Unexpected sphere material in {skin}")
    for index, image in enumerate(images):
        stored = image.removesuffix(".DDS") + ".36T"
        raw = maps[stored]
        # Fetch dimension 3 is a cube, 2 is a volume. The reader checks the layout.
        if len(raw) not in _TEXTURE_BYTES or (int.from_bytes(raw[44:48], "big") >> 9 & 3) != (2 if index else 3):
            raise ValueError(f"Unexpected texture type for {stored}")
    parts = models.load(meshes[mesh], meshes[skin])
    if (len(parts) != 1 or parts[0].bones or parts[0].material != 0
            or (len(parts[0].vertices) // 40, len(parts[0].indices) // 12) != _BOMB_SHAPE):
        raise ValueError(f"{mesh} is not the one rigid sphere")
    return parts[0], [(maps, name) for name in images]


def build(data: Path, level: bytes, archive, texture, batches: list, rigs: list,
          *, throws=()) -> Army:
    """Append the troop meshes to batches and their shared skeletons to rigs.

    archive(suffix) returns the Archive of the mission or the global one.
    texture(archive, name) returns the image index. rigs holds only the
    player's skeleton on entry, already complete.
    """
    # Share the original vertex and palette encoders with the V4 preparer.
    from . import prepare as scene

    if len(rigs) != 1:
        raise ValueError("Expected only the player's skeleton before the troops")
    table = army_data.chardata(archive("res_init")["CHARDATA.SOX"])
    parts = army_data.partstable((data / "partstable.txt").read_text(encoding="latin1"))
    kinds, players = army_data.mission_kinds(level)
    warnings: list[str] = []
    skipped: dict[int, str] = {}

    sources = tuple(archive(s) for s in ("char_res", "char_tex", "res_weapons", "tex_weapons"))
    kinds = army_data.available_kinds(table, kinds, players, archive("res2_res").index,
                                      sources[0], warnings)

    def equipment(row: dict):
        name = row["name"].upper()
        alias = army_data.resource_name(row["Parts file"]).removesuffix(".INFO")
        return parts.get(name, parts.get(alias))

    clips: dict = {}
    cache: dict = {}
    resolved: list[_Type] = []
    for kind in sorted(kinds):
        if not 0 <= kind < len(table):
            skipped[kind] = "No row in CHARDATA.SOX"
            continue
        row = table[kind]
        name = row["name"].upper()
        warn = partial(_warn, warnings, f"kind {kind} ({name})")
        try:
            resolved.append(_resolve(kind, row, equipment(row), sources, clips, cache,
                                     scene.RATE, warn))
        except _DATA_ERRORS as error:
            skipped[kind] = f"{name}: {type(error).__name__}: {error}"

    # One skeleton per animation file, shared by all the types that use it.
    members: dict[str, list[_Type]] = {}
    for unit in resolved:
        members.setdefault(unit.skeleton, []).append(unit)
    used = sum(rig.size * rig.phases for rig in rigs)
    rig_of: dict[str, int] = {}
    for skeleton, units in members.items():
        sockets = sorted({socket for unit in units for socket, _ in unit.pieces if socket})
        rig = scene.Rig(units[0].clip, sockets, 1, used)
        if used + rig.size > MAX_PALETTE:
            for unit in units:
                skipped[unit.kind] = f"{skeleton}: pose palette exceeds {MAX_PALETTE}"
            continue
        rig_of[skeleton] = len(rigs)
        rigs.append(rig)
        used += rig.size

    types: list[tuple[int, int, int, int, str]] = []
    bindings: list[tuple[int, int, int, int, int]] = []
    skins: dict[int, list[list[str]]] = {}
    cloth_parts: list[ClothPart] = []

    def wear(unit: _Type) -> None:
        index = rig_of[unit.skeleton]
        rig = rigs[index]
        clip = unit.clip
        types.append((unit.kind, unit.actor_class, clip.bones, index, unit.skeleton))
        skins[unit.kind] = unit.skins
        for piece, (socket, variants) in enumerate(unit.pieces):
            if piece in unit.cloth:
                skin, loaded = unit.cloth[piece]
                try:
                    cloth_parts.append(_cloth_part(unit.kind, piece, skin, loaded, len(batches)))
                except _DATA_ERRORS as error:
                    warnings.append(f"kind {unit.kind}: {skin}: live cloth omitted, {error}")
            # Keep the original body-anchored geometry as the fallback.
            for variant, meshes in enumerate(variants):
                for mesh in meshes:
                    slots = [texture(source, name) for source, name in mesh.textures]
                    if socket:
                        bones = scene.rigid(clip.bones + rig.sockets.index(socket), mesh.part)
                    elif mesh.remap is None:
                        bones = scene.rigid(mesh.joint, mesh.part)
                    else:
                        bones = scene.skinning(mesh.part, clip, "", mesh.remap)
                    bindings.append((len(batches), unit.kind, piece, variant, len(variants)))
                    batches.append(scene.Draw(
                        scene.ACTOR, scene.shaded_vertices(mesh.part), mesh.part.indices,
                        scene.transform(), slots, bones, actor_material(mesh.part.authored)))

    emitted = {unit.kind: unit for unit in resolved if unit.skeleton in rig_of}
    for unit in emitted.values():
        wear(unit)
    worn = set().union(*map(_maps, emitted.values()))

    # Second jobs come after every real type: they take only what is left free
    # and the types stay sorted by kind. Each needs both jobs already emitted and
    # adds neither a rig nor a socket, so no real type changes because of it.
    for kind, (source, target) in SECOND_JOBS.items():
        if source not in emitted or target not in emitted:
            continue
        own, borrowed, row = emitted[source], emitted[target], table[source]
        label = f"kind {kind:#x} ({row['name'].upper()} as {table[target]['name'].upper()})"
        try:
            if row["Second Job Index"] != target:
                raise ValueError(f"CHARDATA.SOX does not lead from {source} to {target}")
            unit = _resolve(kind, {**row, "ani name": table[target]["ani name"]}, equipment(row),
                            sources, clips, cache, scene.RATE, partial(_warn, warnings, label),
                            group=2 if row["unit type"] == _ARCHER else 1)
            _check_bind(unit, own.clip)
            absent = ({socket for socket, _ in unit.pieces if socket}
                      - set(rigs[rig_of[borrowed.skeleton]].sockets))
            if absent:
                raise ValueError(f"The rig of {borrowed.skeleton} lacks {sorted(absent)}")
            new = _maps(unit) - worn
            meshes = sum(len(variant) for _, variants in unit.pieces for variant in variants)
            if len(batches) + meshes > _MAX_BATCHES or _images(batches) + len(new) > _MAX_IMAGES:
                raise ValueError("no room left for its batches or maps")
        except _DATA_ERRORS as error:
            skipped[kind] = f"{label}: {type(error).__name__}: {error}"
            continue
        wear(unit)
        worn |= new
    army = Army(types, bindings, skipped, warnings, skins, cloth_parts=cloth_parts)

    # Last, so that it takes only what the types above left free. Every check
    # comes before the first append.
    for unit in resolved:
        if (unit.kind != _BROKEN_BASE or unit.skeleton not in rig_of
                or unit.wreck is None or unit.wreck[0] != _BROKEN_SKIN):
            continue
        try:
            part, textures = _broken_mesh(unit)
            if (len(rigs) >= _MAX_RIGS or used + _BROKEN_JOINTS > MAX_PALETTE
                    or len(batches) >= _MAX_BATCHES):
                raise ValueError("no room left for its rig or batch")
        except _DATA_ERRORS as error:
            warnings.append(f"{_BROKEN_SKIN}: broken state left out, {error}")
            continue
        slots = [texture(source, name) for source, name in textures]
        types.append((_BROKEN_KIND, unit.actor_class, _BROKEN_JOINTS, len(rigs), _BROKEN_MESH))
        rigs.append(scene.Rig(_Still(_BROKEN_JOINTS, scene.RATE), [], 1, used))
        used += _BROKEN_JOINTS
        bindings.append((len(batches), _BROKEN_KIND, 0, 0, 1))
        # The BM indices are the palette slots, so they are used as they are.
        batches.append(scene.Draw(
            scene.ACTOR, scene.shaded_vertices(part), part.indices,
            scene.transform(), slots, part.bones, actor_material(part.authored)))
        skins[_BROKEN_KIND] = [[]]
        army.bones[_BROKEN_KIND] = part.bone_names

    # All the autonomous rigid models come last and share one still pose.
    rigid = [(kind, stem, vtable,
              partial(_shot_mesh, stem + ".SKIN", sources[2], sources[3], cache), False)
             for kind, stem, vtable, shooter in _SHOTS
             if any(unit.skeleton in rig_of and unit.actor_class == shooter
                    and _lists(equipment(table[unit.kind]), stem + ".SKIN") for unit in resolved)]
    required_spheres = any(0 <= kind < len(table) and table[kind]["unit type"] == _TYURRU
                           for kind in players)
    if required_spheres or _BOMB_STEM + ".SKIN" in archive("res2_res"):
        rigid.append((_BOMB_KIND, _BOMB_STEM, _BOMB_VTABLE,
                      partial(_sphere_mesh, archive, False), required_spheres))
        rigid.append((RYVIUS, "RYVIUS", _RYVIUS_CLASS,
                      partial(_sphere_mesh, archive, True), required_spheres))
    if throws:
        for kind, weapon in zip(_THROW_KINDS, throws, strict=True):
            stem = weapon.removesuffix(".BM")
            rigid.append((kind, stem, _THROW_CLASS,
                          partial(_shot_mesh, stem + ".SKIN", sources[2], sources[3], cache), True))
    still = None
    for kind, stem, vtable, load, required in rigid:
        skin = stem + ".SKIN"
        try:
            part, textures = load()
            new = {(id(source), image) for source, image in textures} - worn
            # A map that no unit wears counts as new, even if the hero or the map
            # already loaded it.
            if (len(batches) >= _MAX_BATCHES or _images(batches) + len(new) > _MAX_IMAGES
                    or still is None and (len(rigs) >= _MAX_RIGS or used >= MAX_PALETTE)):
                raise ValueError("no room left for its rig, batch or maps")
        except (*_DATA_ERRORS, FileNotFoundError) as error:
            if required:
                raise ValueError(f"{skin}: this mission needs it, {error}") from error
            warnings.append(f"{skin}: rigid model left out, {error}")
            continue
        if still is None:
            still = len(rigs)
            rigs.append(scene.Rig(_Still(1, scene.RATE), [], 1, used))
            used += 1
        slots = [texture(source, name) for source, name in textures]
        worn |= new
        # Each sphere has a shader of its own.
        material = None if kind in (_BOMB_KIND, RYVIUS) else actor_material(part.authored)
        mesh = _BOMB_STEM if kind == RYVIUS else stem
        types.append((kind, vtable, 1, still, mesh + ".BM"))
        bindings.append((len(batches), kind, 0, 0, 1))
        batches.append(scene.Draw(
            scene.ACTOR, scene.shaded_vertices(part), part.indices,
            scene.transform(), slots, scene.rigid(0, part), material))
        skins[kind] = [[]]
    return army

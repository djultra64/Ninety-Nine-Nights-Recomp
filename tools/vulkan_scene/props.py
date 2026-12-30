"""Live rows of the BSMAP object section: models, rigid pieces and baked clips.

A row is live when the game can break, open, move or remove it. Every other
row keeps its fixed instance in the scenery.
"""

from __future__ import annotations

from dataclasses import dataclass, field, replace
import struct

from . import animation, models
from .assets import skin_records
from .prepare import PROP, Draw, shaded_vertices, transform


BREAKABLE, DOOR, TRAP, CHEST, DYNAMIC, PICKUP, MILL = range(1, 8)
CLASSES = {BREAKABLE: "breakable", DOOR: "door", TRAP: "trap", CHEST: "chest",
           DYNAMIC: "dynamic", PICKUP: "pickup", MILL: "mill"}
BRIDGE_MODE, STONE_MODE = 3, 4  # Breakables of subtypes 2 and 8, after the authored modes 0..2.
NONE = 0xFFFFFFFF
CHEST_LIFT = 80.  # Constant height of a chest over the ground.
_TOLERANCE = 2e-3  # The mill's blade bones share one motion within .0014.
_WORDS = struct.Struct(">29I")


@dataclass(frozen=True)
class Skin:
    name: str
    breakable: int
    effect: int
    dynamic: int
    subtype: int
    broken: int  # SKINLIST id of the broken model, or NONE
    fades: int  # in front of the player, when the row has an object of its own
    shadow: int
    mode: int

    @property
    def live(self) -> int:
        """Class of its rows, or 0 when nothing can change them."""
        fixed = {3: DOOR, 5: TRAP, 6: 0, 7: PICKUP, 11: CHEST}
        if self.subtype in fixed:
            return fixed[self.subtype]
        if self.subtype == 10 and not self.breakable:
            raise ValueError(f"Unsupported looping object {self.name}")
        if self.breakable or self.subtype in (2, 8):
            # Without a broken model the game never replaces the object.
            if self.broken == NONE:
                return 0
            return MILL if self.subtype == 10 else BREAKABLE
        return DYNAMIC if self.dynamic and self.subtype not in (4, 12) else 0

    def attenuation(self, named: bool) -> int:
        """How 820E2018 fades a fixed row between the player and the camera.

        1 for a row without an object, which the game finds by map cell. 2 for
        an object that allows it, found by distance. 0 for the others.
        """
        if (self.subtype in (2, 3, 4, 5, 7, 8, 10, 11, 12) or self.breakable or self.dynamic
                or self.effect in (1, 2) or named):
            return 2 if self.fades else 0
        return 1


@dataclass(frozen=True)
class Model:
    name: str
    joints: int
    frames: tuple[int, ...]
    matrix: int
    moving: int


@dataclass(frozen=True)
class Piece:
    model: int
    batch: int
    joint: int  # NONE for the root
    keep: bool


@dataclass(frozen=True)
class Row:
    ordinal: int
    kind: int
    mode: int
    intact: int
    broken: int
    shadow: bool
    fades: bool
    root: bytes


@dataclass
class Table:
    count: int  # every row of the section, live or not
    models: list[Model] = field(default_factory=list)
    pieces: list[Piece] = field(default_factory=list)
    rows: list[Row] = field(default_factory=list)
    matrices: list[tuple] = field(default_factory=list)

    def write(self, out):
        out.write(struct.pack("<5I", self.count, len(self.models), len(self.pieces),
                              len(self.rows), len(self.matrices)))
        for m in self.models:
            frames = m.frames + (0,) * (4 - len(m.frames))
            out.write(struct.pack("<64s8I", m.name.encode("ascii"), m.joints, len(m.frames),
                                  *frames, m.matrix, m.moving))
        for p in self.pieces:
            out.write(struct.pack("<4I", p.model, p.batch, p.joint, p.keep))
        for r in self.rows:
            out.write(struct.pack("<6I", r.ordinal, r.kind, r.mode, r.intact, r.broken,
                                  r.shadow | r.fades << 1))
            out.write(r.root)
        for matrix in self.matrices:
            out.write(struct.pack("<16f", *matrix))


def catalogue(skinlist: bytes) -> dict[int, Skin]:
    result = {}
    for key, name, record in skin_records(skinlist):
        w = _WORDS.unpack_from(record, 68)
        result[key] = Skin(name, w[1], w[2], w[4], w[5], w[6], w[7], w[9], w[28])
    return result


def _static_bodies(physics: bytes) -> set[str]:
    """Bodies of a broken model that stay when the game hides the loose ones."""
    cells, at = [], 4
    for _ in range(struct.unpack_from(">I", physics)[0]):
        kind, value = struct.unpack_from(">2I", physics, at)
        at += 8
        if kind == 4:
            cells.append(physics[at:at + value].rstrip(b"\0").decode("latin1"))
            at += value
        elif kind in (5, 6):
            cells.append(None)
        else:
            raise ValueError("Unsupported physics table")
        at += 8  # Column and row of the cell.
    return {cells[i + 1].casefold() for i, cell in enumerate(cells) if cell == "ActorInfo"
            and (cells[i + 1].casefold() == "b_root" or cells[i + 2] not in ("", "NotCol"))}


def _joint_order(parts) -> list[str]:
    """Union of the bone names by first appearance, as the game builds it."""
    return list(dict.fromkeys(name for part in parts for name in part.bone_names))


def _owners(part) -> list[int]:
    """The only bone of every vertex, as an index of the part's own names."""
    result = []
    for *ids, w0, w1, w2, w3 in struct.iter_unpack("<4H4f", part.bones):
        if w1 or w2 or w3:
            raise ValueError(f"Blended vertex in {part.name}")
        result.append(ids[0])
    return result


def _split(part, joint_of):
    """Yield (joint, vertices, indices) for every rigid piece of a skinned mesh."""
    names = [joint_of(name) for name in part.bone_names]
    owners = [names[i] for i in _owners(part)]
    groups = {}
    for triangle in struct.iter_unpack("<3I", part.indices):
        # A few broken triangles span two bones. They follow the majority.
        a, b, c = (owners[i] for i in triangle)
        groups.setdefault(b if b == c else a, []).extend(triangle)
    for joint, ids in groups.items():
        order = {old: new for new, old in enumerate(dict.fromkeys(ids))}
        yield (joint, b"".join(part.vertices[40*i:40*i + 40] for i in order),
               struct.pack(f"<{len(ids)}I", *(order[i] for i in ids)))


def _bake(ba: bytes, used):
    """Return the clip lengths, the moving group of each name and the matrices.

    Bones that never leave the bind pose belong to the root. Bones that share
    one motion share one group.
    """
    clips = [animation.load(ba, i) for i in range(struct.unpack_from(">4I", ba)[3])]
    if not 1 <= len(clips) <= 4:
        raise ValueError("Unsupported clip count")
    lookup = {name.casefold(): i for i, name in enumerate(clips[0].names)}
    poses = [clip.sample(frame / clip.fps) for clip in clips for frame in range(clip.frames)]

    def same(a, b):
        return all(abs(x - y) <= _TOLERANCE for x, y in zip(a, b))

    identity = tuple(float(i % 5 == 0) for i in range(16))
    if len(clips) == 4 and not all(same(m, identity) for m in poses[0]):
        raise ValueError("Animated object does not rest in its bind pose")
    groups, tracks = {}, []
    for name in used:
        index = lookup.get(name.casefold())
        if index is None:
            if name.casefold() not in ("scene root", "b_root"):
                raise ValueError(f"Unknown animated bone {name}")
            groups[name] = NONE
            continue
        track = [pose[index] for pose in poses]
        if all(same(m, identity) for m in track):
            groups[name] = NONE
            continue
        found = next((i for i, other in enumerate(tracks) if all(map(same, track, other))), None)
        if found is None:
            found = len(tracks)
            tracks.append(track)
        groups[name] = found
    return tuple(clip.frames for clip in clips), groups, tracks


class _Builder:
    def __init__(self, world, physics, load, surface, batches, result):
        self.world, self.physics = world, physics
        self.load, self.surface = load, surface
        self.batches, self.result = batches, result
        self.table = result.props
        self.known = {}
        self.boxes = {}

    def model(self, name: str, *, animated=False, broken=False) -> int:
        key = name, animated, broken
        if key in self.known:
            return self.known[key]
        parts, materials = self.load(name)
        stem = name.removesuffix(".SKIN")
        joints = _joint_order(parts)
        visible = [replace(part, vertices=shaded_vertices(part)) for part in parts
                   if not part.reserved and part.texture]
        self.result.omitted.extend([name, part.name, 1] for part in parts
                                   if not part.reserved and not part.texture)
        frames, tracks, keep = (), [], {NONE}
        if animated:
            used = dict.fromkeys(bone for part in visible
                                 for bone in (part.bone_names if part.bones else (part.parent,)))
            frames, groups, tracks = _bake(self.world[stem + ".BA"], used)
            joint_of = groups.__getitem__
        elif broken:
            order = {bone: i for i, bone in enumerate(joints)}
            joint_of = order.__getitem__
            fixed = _static_bodies(self.physics[stem + ".BIN"])
            keep |= {i for i, bone in enumerate(joints) if bone.casefold() in fixed}

        # One draw for everything that shares the bone and the material.
        merged = {}
        for part in visible:
            surface = self.surface(name, part, materials[part.material])
            if part.bones and (animated or broken):
                meshes = _split(part, joint_of)
            else:
                # Only animated models attach a rigid mesh to its parent bone.
                joint = joint_of(part.parent) if animated else NONE
                meshes = ((joint, part.vertices, part.indices),)
            for joint, vertices, indices in meshes:
                merged.setdefault((joint, *surface), []).append((vertices, indices))
        if not merged:
            raise ValueError(f"Nothing to draw in live object {name}")
        index = self.known[key] = len(self.table.models)
        self.table.models.append(Model(stem + ".BM", len(joints), frames,
                                       len(self.table.matrices), len(tracks)))
        self.table.matrices.extend(m for pose in zip(*tracks) for m in pose)
        for (joint, slots, material), meshes in merged.items():
            vertices, indices = bytearray(), bytearray()
            for points, ids in meshes:
                base = len(vertices) // 40
                vertices += points
                indices += struct.pack(f"<{len(ids)//4}I",
                                       *(i + base for i, in struct.iter_unpack("<I", ids)))
            batch = len(self.batches)
            self.batches.append(Draw(PROP, bytes(vertices), bytes(indices), transform(), list(slots),
                                     material=material))
            self.table.pieces.append(Piece(index, batch, joint, broken and joint in keep))
        return index

    def radius(self, name: str) -> float:
        """Radius of the game's sphere, from the unscaled box of the model."""
        if name not in self.boxes:
            points = [p for part in self.load(name)[0] if not part.reserved
                      for p in struct.iter_unpack("<f4xf28x", part.vertices)]
            x, z = zip(*points)
            self.boxes[name] = (max(x) - min(x) + max(z) - min(z)) * .25
        return self.boxes[name]


def _root(kind, name, position, root, ground, builder) -> bytes:
    """Initial matrix of the two classes that the game sets on the ground."""
    x, y, z = position
    if kind == CHEST:
        return transform((x, ground.height_at(x, z) + CHEST_LIFT, z))
    if kind == DYNAMIC:
        radius, height = builder.radius(name), ground.height_at(x, z)
        if height > y - radius:
            return root[:52] + struct.pack("<f", height + .9 * radius) + root[56:]
    return root


def build(world, physics, load, surface, rows, skins, batches, result):
    """Append the live models and fill result.props.

    rows holds (ordinal, skin, position, base matrix) in ascending order.
    surface(name, part, material) returns the texture slots and the placed
    material of one mesh.
    """
    builder = _Builder(world, physics, load, surface, batches, result)
    for ordinal, skin, position, root in rows:
        kind = skin.live
        intact = builder.model(skin.name, animated=kind in (DOOR, TRAP, MILL))
        broken, mode = NONE, 0
        if kind in (BREAKABLE, MILL):
            broken = builder.model(skins[skin.broken].name, broken=True)
            mode = {2: BRIDGE_MODE, 8: STONE_MODE}.get(skin.subtype, skin.mode)
            if mode > STONE_MODE or skin.mode > 2:
                raise ValueError(f"Unknown removal mode in {skin.name}")
        result.props.rows.append(Row(ordinal, kind, mode, intact, broken, skin.shadow != 0, skin.fades != 0,
                                     _root(kind, skin.name, position, root, result.ground, builder)))

"""Prepare a private VF_IN scene for the Vulkan prototype from the installed game."""

from __future__ import annotations

import argparse
from collections import defaultdict
from dataclasses import dataclass, field, replace
import hashlib
import json
import math
from pathlib import Path
import struct
from tempfile import NamedTemporaryFile

from . import animation, models, terrain, troops
from .assets import Archive, placements, publish, sections, spawn
from .materials import PlacedMaterial


# The byte order of a row-vector transform matches a GLSL column-vector mat4
# after transposition. The reader never consumes pointers into the game.
MATRIX = struct.Struct("<16f")
BONES = struct.Struct("<4H4f")
TERRAIN, PROP, ACTOR, SKY = range(4)
RATE = 120  # Three samples per 40 Hz BA key, including the leader's 81-key loop.
SHELL, SOLID, VEILED = 1, 2, 4  # Bits of shaded_vertices().


def transform(xyz=(0., 0., 0.), yaw=0., scale=(1., 1., 1.), palette=0, unit=0) -> bytes:
    c, s = math.cos(yaw), math.sin(yaw)
    x, y, z = scale
    # Two zeros of the affine matrix carry the palette base and the soldier id
    # (0 = not a soldier). The shader must restore both before multiplying.
    return MATRIX.pack(c*x, 0, -s*x, palette, 0, y, 0, unit, s*z, 0, c*z, 0, *xyz, 1)


def placement(position, angle, scale) -> bytes:
    """Base matrix of a map object from its authored angle and scale bytes.

    The game scales before turning and then normalizes the axes, so uneven
    horizontal scales also change the angle.
    """
    sx, sy, sz = (.5 + v/100 for v in scale)
    turn = angle * math.tau/256
    return transform(position, -math.atan2(math.sin(turn) * sx, math.cos(turn) * sz), (sx, sy, sz))


def skinning(part: models.Part, clip: animation.Clip, accessory: str, physics=None) -> bytes:
    lookup = {name.casefold(): i for i, name in enumerate(clip.names)}

    def joint(name: str) -> int:
        key = name.casefold()
        if key in lookup:
            return lookup[key]
        # The external cloth solver is not run in the standalone scene.
        if accessory == "_HAIR":
            return lookup["bip01 head"]
        if accessory == "_MANTLE":
            return lookup["bip01 spine" if key == "b_ph_200" else "bip01 pelvis"]
        raise ValueError(f"Unresolved bone {name!r} on {part.name}")

    if not part.bones:
        return BONES.pack(joint(part.parent), 0, 0, 0, 1, 0, 0, 0) * (len(part.vertices) // 40)
    remap = [joint(n) if physics is None else physics[n] for n in part.bone_names]
    data = bytearray(len(part.bones))
    for i, v in enumerate(BONES.iter_unpack(part.bones)):
        BONES.pack_into(data, i * BONES.size, *(remap[j] for j in v[:4]), *v[4:])
    return bytes(data)


@dataclass
class Rig:
    clip: animation.Clip
    sockets: list[str]
    phases: int = 1
    base: int = 0
    # Physics pieces have their own joint order. Use body joints for the
    # standalone idle preview, retaining the real slots for mission samples.
    fallback: list[int] = field(default_factory=list)

    @property
    def size(self):
        return self.clip.bones + len(self.sockets) + len(self.fallback)

    @property
    def frames(self):
        return round(self.clip.frames * RATE / self.clip.fps)

    def register_piece(self, parts, accessory, count):
        lookup = {}
        for part in parts:
            for name in part.bone_names:
                if name in lookup:
                    continue
                lookup[name] = self.size
                joint = ("Bip01 Head" if accessory == "_HAIR" else
                         "Bip01 Spine" if name.casefold() == "b_ph_200" else "Bip01 Pelvis")
                self.fallback.append(self.clip.names.index(joint))
        if len(lookup) != count:
            raise ValueError(f"Unexpected {accessory} joint count")
        return lookup

    def socket_joints(self):
        return [self.clip.names.index(s) for s in self.sockets]

    def write(self, out):
        out.write(struct.pack("<3I", self.size, self.frames, self.phases))
        sockets = self.socket_joints()
        for i in range(self.frames):
            world = self.clip.world(i / RATE)
            bones = self.clip.palette(world)
            for matrix in (*bones, *(world[j] for j in sockets), *(bones[j] for j in self.fallback)):
                out.write(MATRIX.pack(*matrix))


def rigid(joint, part):
    return BONES.pack(joint, 0, 0, 0, 1, 0, 0, 0) * (len(part.vertices)//40)


def roster(units, rig_of):
    """List (group, slot, type, rig) by (group, slot). Unit id = position + 1."""
    found = {}
    for unit in units:
        rig = rig_of.get(id(unit.clip))
        if rig is None:
            raise ValueError(f"Unit type {unit.kind} has no rig")
        if len(unit.soldiers) != len(unit.instances):
            raise ValueError(f"Unit type {unit.kind} has instances without a soldier slot")
        worn = set()
        for group, slot, kind in unit.soldiers:
            if (group, slot) in worn:
                raise ValueError(f"Duplicate soldier slot {group}:{slot}")
            worn.add((group, slot))
            # Every part of one soldier must agree on the type and the skeleton.
            if (group < 0 or slot < 0 or kind != unit.kind
                    or found.setdefault((group, slot), (kind, rig)) != (kind, rig)):
                raise ValueError(f"Wrong soldier slot {group}:{slot}")
    return [(*key, *found[key]) for key in sorted(found)]


def write_roster(out, entries, rigs):
    out.write(struct.pack("<I", len(entries)))
    for entry in entries:
        out.write(struct.pack("<4I", *entry))
    for rig in rigs:
        joints = rig.socket_joints()
        out.write(struct.pack(f"<2I{len(joints)}I", rig.clip.bones, len(joints), *joints))


def add_soldiers(units, texture, batches, rigs):
    # Four phases per common animation keep the head, body and weapon together
    # without uploading one copy of a skeleton per soldier.
    rig_of = {}
    base = rigs[0].size
    for unit in units:
        if id(unit.clip) in rig_of:
            continue
        slots = sorted({u.slot for u in units if u.clip is unit.clip and u.slot})
        rig = Rig(unit.clip, slots, 1 if unit.kind == 35 else 4, base)
        rig_of[id(unit.clip)] = len(rigs)
        base += rig.size * rig.phases
        rigs.append(rig)
    if base > 512:
        raise ValueError("Scene exceeds the frame palette")
    entries = roster(units, rig_of)
    unit_ids = {(group, slot): i for i, (group, slot, _, _) in enumerate(entries, 1)}
    for unit in units:
        rig = rigs[rig_of[id(unit.clip)]]
        instances = bytearray()
        for (x, y, z, yaw), (group, slot, _) in zip(unit.instances, unit.soldiers):
            phase = ((round(x) * 31 + round(z) * 17) // 173) % rig.phases
            instances += transform((x, y, z), yaw, palette=rig.base + phase*rig.size,
                                   unit=unit_ids[group, slot])
        slots = [texture(source, name) for source, name in unit.textures]
        if unit.slot:
            bones = rigid(unit.clip.bones + rig.sockets.index(unit.slot), unit.part)
        else:
            bones = skinning(unit.part, unit.clip, unit.accessory)
        batches.append(Draw(ACTOR, shaded_vertices(unit.part), unit.part.indices,
                            bytes(instances), slots, bones))
    return entries


def both_faces(part: models.Part) -> models.Part:
    """The back faces and then the front ones, as the game draws a layered blend."""
    corners = struct.unpack(f"<{len(part.indices) // 4}I", part.indices)
    turned = [i for a, b, c in zip(*[iter(corners)] * 3) for i in (a, c, b)]
    return replace(part, indices=struct.pack(f"<{len(corners)}I", *turned) + part.indices, one_sided=True)


def layered(part: models.Part, material: PlacedMaterial) -> list[tuple[models.Part, PlacedMaterial]]:
    """The draws of one placed mesh.

    0x822CF938 draws a layered blend three times. First come the texels of alpha
    one, on both faces and writing depth, and then the rest of the back faces and
    of the front ones, without it. An opacity below one leaves the first draw empty.
    """
    if not (material.translucent and part.authored.layered):
        return [(part, material)]
    result = [(replace(both_faces(part), texels=VEILED), material)]
    if material.opacity * material.ambient[3] >= 1:
        solid = replace(part, one_sided=False, texels=SOLID)
        result.insert(0, (solid, replace(material, translucent=False, opacity=1.)))
    return result


def shaded_vertices(part: models.Part) -> bytes:
    # Only the terrain uses the two colour channels. The actor and prop shaders
    # read the last uint as a bit mask. SHELL drops the back faces:
    # on tabards both sides share positions, and the inside uses a dark patch.
    # SOLID keeps the texels of alpha one and VEILED drops them.
    flags = (SHELL if part.one_sided else 0) | part.texels
    data = bytearray(part.vertices)
    for i in range(36, len(data), 40):
        struct.pack_into("<I", data, i, flags)
    return bytes(data)


@dataclass
class Draw:
    kind: int
    vertices: bytes
    indices: bytes
    instances: bytes
    textures: list[int]
    bones: bytes = b""
    material: PlacedMaterial | None = None  # Written apart, in the campaign profile.

    def write(self, out):
        v, i, n = len(self.vertices)//40, len(self.indices)//4, len(self.instances)//64
        if min(v, i, n) < 1 or i % 3 or len(self.bones) != (v * BONES.size if self.kind == ACTOR else 0):
            raise ValueError("Invalid mesh or joint count")
        slots = self.textures + [self.textures[0]] * (7 - len(self.textures))
        out.write(struct.pack("<11I", self.kind, v, i, n, *slots))
        out.write(self.vertices)
        out.write(self.bones)
        out.write(self.indices)
        out.write(self.instances)


def prepare(data: Path, destination: Path) -> dict:
    pack = data / "PackedResources"
    sources = {}

    def archive(key, prefix="vf_in_"):
        name = f"{prefix}{key}.pak"
        result = Archive(pack / name)
        sources[name] = result.sha256
        return result

    world, actors = archive("res1_res"), archive("char_res")
    surfaces, costumes = archive("res1_tex"), archive("char_tex")
    level = world["VF_IN.BSMAP"]
    bif = (data / "billboardgrassinfo.bif").read_bytes()
    sources["billboardgrassinfo.bif"] = hashlib.sha256(bif).hexdigest()
    ground = terrain.load(level, bif.decode("ascii"))
    x, z = spawn(level)
    origin = x, ground.height_at(x, z), z
    # The third map-light axis points downwards. Shading uses the direction to the sun.
    light = struct.unpack_from(">3f", level, sections(level)[9] + 44)
    sun = tuple(-t for t in light)
    images = {}
    batches = []

    def texture(source, name):
        key = name.upper().removesuffix(".DDS") + ".36T"
        tag = (source, key)
        if tag not in images:
            if key not in source:
                raise ValueError(f"Missing diffuse texture {key}")
            images[tag] = len(images)
        return images[tag]

    def model(source, skin):
        return models.load(source[skin.removesuffix(".SKIN") + ".BM"], source[skin])

    for part in model(world, "S_VF_IN_00.SKIN"):
        batches.append(Draw(SKY, part.vertices, part.indices, transform(),
                            [texture(surfaces, part.texture)]))

    batches.append(Draw(TERRAIN, ground.vertices, ground.indices, transform(),
                        [texture(surfaces, name)
                         for name in [*ground.tiles, ground.blend, "VF_IN_LIGHTMAP.DDS"]]))
    atlas = texture(surfaces, ground.atlas)

    groups = defaultdict(bytearray)
    for name, pos, angle, scale in placements(level, world["SKINLIST.DAT"]):
        groups[name] += placement(pos, angle, scale)
    omitted = []
    for name, instances in groups.items():
        for part in model(world, name):
            if not part.texture:
                omitted.append([name, part.name, len(instances)//64])
                continue
            batches.append(Draw(PROP, shaded_vertices(part), part.indices, bytes(instances),
                                [texture(surfaces, part.texture)]))

    clip = animation.load(actors["C_LP_KF1.BA"])
    if clip.bones != 75 or clip.names[65] != "Dummy_WP_R":
        raise ValueError("Unexpected player skeleton")
    hero = Rig(clip, ["Dummy_WP_R"])
    rigs = [hero]
    for accessory in ("", "_HAIR", "_MANTLE"):
        parts = model(actors, "C_LP_KF1" + accessory + ".SKIN")
        physics = hero.register_piece(parts, accessory, 15 if accessory == "_HAIR" else 87) if accessory else None
        for part in parts:
            base = part.texture.removesuffix(".DDS")
            slots = [texture(costumes, part.texture), texture(costumes, base + "_SPEC.DDS")]
            if base + "_NORMAL.36T" in costumes:
                slots.append(texture(costumes, base + "_NORMAL.DDS"))
            batches.append(Draw(ACTOR, shaded_vertices(part), part.indices,
                                transform(origin), slots, skinning(part, clip, accessory, physics)))

    # partstable.txt assigns the two W3 meshes to the right-hand socket.
    # Their local origin is the grip. Use the world joint, not its skinning delta.
    arms, metals = archive("res_weapons", ""), archive("tex_weapons", "")
    for part in model(arms, "C_LP_KF_W3.SKIN"):
        if not part.texture:
            continue
        slots = [texture(metals, part.texture), texture(metals, "C_LP_KF_W3_SPEC.DDS")]
        batches.append(Draw(ACTOR, shaded_vertices(part), part.indices, transform(origin),
                            slots, rigid(clip.bones, part)))

    units, formation = troops.load(level, ground, actors, costumes, arms, metals)
    if formation != {7: 270, 85: 252, 13: 64, 35: 1}:
        raise ValueError("Unexpected initial formation in VF_IN")
    entries = add_soldiers(units, texture, batches, rigs)
    bone_count = sum(rig.size * rig.phases for rig in rigs)
    destination.parent.mkdir(parents=True, exist_ok=True)
    if destination.exists():
        raise FileExistsError(f"Choose a new private output path: {destination}")
    temp = None
    try:
        with NamedTemporaryFile(dir=destination.parent, delete=False) as out:
            temp = Path(out.name)
            out.write(struct.pack("<8s7I8f", b"N3VKS004", len(images), len(batches),
                                  len(ground.grass) // 48, atlas, len(rigs), bone_count, RATE,
                                  *origin, 1., *sun, 0.))
            for source, name in images:
                payload = source[name]
                out.write(struct.pack("<I", len(payload)))
                out.write(payload)
            for draw in batches:
                draw.write(out)
            out.write(ground.grass)
            for rig in rigs:
                rig.write(out)
            write_roster(out, entries, rigs)
        # Create only a new output, even if the requested path changed during import.
        publish(temp, destination)
    finally:
        if temp is not None:
            temp.unlink(missing_ok=True)
    with destination.open("rb") as stream:
        sha = hashlib.file_digest(stream, "sha256").hexdigest()
    return dict(scene="VF_IN", sha256=sha, source_sha256=sources, origin=origin, sun=sun,
                images=len(images), objects=sum(len(v)//64 for v in groups.values()),
                meshes=len(groups), omitted_untextured=omitted,
                grass=len(ground.grass)//48, batches=len(batches)+1,
                triangles=sum(len(d.indices)//12 * (len(d.instances)//64) for d in batches)
                          + len(ground.grass)//24,
                soldiers=sum(formation.values()), units=formation, troop_batches=len(units), palette_size=bone_count,
                rigs=[dict(bones=r.clip.bones, sockets=r.sockets, physics=len(r.fallback),
                           poses=r.frames, phases=r.phases) for r in rigs],
                sample_hz=RATE, assumed_animation_hz=clip.fps)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("data", type=Path, help="Path to the installed game's data directory")
    ap.add_argument("out", type=Path, help="New private .n3scene file outside source control")
    args = ap.parse_args()
    print(json.dumps(prepare(args.data, args.out), indent=2))


if __name__ == "__main__":
    main()

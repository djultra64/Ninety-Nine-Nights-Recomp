"""Models of the real-time movies that one mission plays.

Bodies, weapons, objects and every piece of hair or cloth are separate models,
named by their SKIN. The game animates them, so nothing here holds a pose: a
model lists the joints its vertices use and the live reader fills them by name.

The arrow over the target squad and the inventory objects that enemies drop go
with them in every mission, and the cloud of the wind orb where the packs ship it. They are no movie models, but they need the
same: a skinned mesh posed by the game.

The vertices carry the joint numbers of their own model. The heroes and troops
that also fight are therefore emitted again, but share their textures.
"""

from __future__ import annotations

from collections import ChainMap, Counter
from dataclasses import dataclass, field, replace
import re
import struct
from types import SimpleNamespace

from . import animation, army, models, player, prepare, rtm
from .materials import PlacedMaterial, actor_material


BODY, RIGID, CLOTH = 1, 2, 4
_INPHYY = 1002
_ARROW = "MN_ENEMY_TARGET_ARROW.SKIN"
_SPARKS = "ORBSPARKCLOUD"  # Its two clips share one order of joints, that of the live palette.
# ACT_PLAY_REALTIME_MOVIE with its one parameter, a string.
_CODE = 106
_PLAY = re.compile(re.escape(struct.pack(">5I", _CODE, 1, 2, 0, 5)))
# Both of its triggers are marked as removed, and no pack ships it.
_ABSENT = r"M6\IN\FWI05B\X.BSRTM"
# The orbs of the epilogues CED01 and PFVED bend a copy of the screen. What each of
# their two programs adds of the volume map, the cube map, that copy and the light.
_DISTORTED = {"volumetexmeshdistortion.fx": (.3, .2, .6, .8), "volumetexmeshdistortion2.fx": (.3, .5, .1, .3)}
# Without one of their own maps, the opaque object that the packs of both movies make
# of the same sphere (CED01_ORB_GB.SKIN, AW01_ORB.SKIN) lends them its material.
_GREY = (0.753000020980835,) * 3 + (1.,)
_ORB = models.Material("specular.fx", ("ORB.DDS", "ORB_SPEC.DDS"), {
    "materialambient": (1.,) * 4, "materialdiffuse": _GREY, "materialspecular": (1.,) * 4,
    "specularpower": (15.,)}, 0, 1., False, False)


@dataclass(frozen=True)
class Model:
    skin: str
    model: str
    flags: int
    joints: tuple[str, ...]  # One unnamed joint, the object itself, when RIGID.
    anchor: int | None  # CLOTH only: the joint of the wearer's model that holds it.
    first_batch: int
    batches: int


@dataclass
class Cinema:
    scenes: dict[str, dict] = field(default_factory=dict)
    absent: list[str] = field(default_factory=list)
    models: list[Model] = field(default_factory=list)  # Ascending by SKIN.
    simplified: list[str] = field(default_factory=list)  # SKINs drawn with _ORB.


def _played(script: bytes) -> Counter:
    """Path of every movie that the mission script plays, with its number of uses."""
    result = Counter()
    for match in _PLAY.finditer(script):
        start = match.end() + 4
        end = start + int.from_bytes(script[match.end():start], "big")
        path = script[start:end].decode("cp949").upper()
        if not path.endswith(".BSRTM") or script[end:end + 4] != struct.pack(">I", _CODE):
            raise ValueError("Unexpected movie action in the mission script")
        result[path] += 1
    return result


def _arms(kind: int) -> list[str]:
    """SKIN of every weapon that a hero can equip."""
    if kind == _INPHYY:
        return [f"C_LP_KF_W{i}.SKIN" for i in range(1, 9)]
    return [name.removesuffix(".BM") + ".SKIN" for name in player.trail_weapons(kind)]


class _White:
    """An archive with one white texture, for the materials without a map."""

    name = "WHITE.DDS"

    def __contains__(self, name):
        return name == "WHITE.36T"

    def __getitem__(self, name):
        # A tiled BC1 image of 128 by 128, all of its texels in the first colour.
        head = struct.pack(">6I6I", 8192, 8192, 0, 0, 0, 0, 0x81000002, 0x52, 0xFE07F, 0xD10, 0, 0x200)
        return head.ljust(4096, b"\0") + b"\xFF\xFF\xFF\xFF\0\0\0\0" * 1024


_WHITE = _White()


def _orb(part: models.Part, images) -> tuple[models.Part, list, PlacedMaterial] | None:
    """Mesh, maps and material of a distorted orb, if its packs have what it samples.

    The cube in the first slot tells the reader. The strength marks the blend.
    """
    material = part.authored
    volume, cube = (material.maps + ("", ""))[:2]
    if any(name.removesuffix(".DDS") + ".36T" not in images for name in (volume, cube)):
        return None
    if material.blend and material.layered:
        part = prepare.both_faces(part)
    return (part, [(images, name) for name in (cube, volume, volume, cube, cube, cube, cube)],
            PlacedMaterial(False, 1., 0., 1, _DISTORTED[material.effect], (1., 1., 1., 0.), (1., 1., 1., 2.),
                           float(bool(material.blend)), 1.))


def _sparks(archive) -> tuple[str, tuple[str, ...], list[models.Part]]:
    """The cloud of the wind orb, with the piece of its puff in the texture coordinates.

    ORBSPARKCLOUD_POINT.SKIN draws a point on every vertex of the same mesh, and fx_cloud.fx
    picks one of four puffs from the two first weights. The solid one has no map.
    """
    mesh = archive[_SPARKS + ".BM"]
    clips = [animation.load(archive[_SPARKS + suffix]).names for suffix in (".BA", "2.BA")]
    names = tuple(name.upper() for name in clips[0])
    if clips[0] != clips[1] or len(set(names)) != len(names):
        raise ValueError("The two clips of the spark cloud differ in their joints")
    if any(models.parse_skin(archive[_SPARKS + skin])[0] != _SPARKS + ".BM" for skin in ("_POINT.SKIN", ".SKIN")):
        raise ValueError("The two spark clouds use different meshes")
    parts = []
    for part in models.load(mesh, archive[_SPARKS + ".SKIN"]):
        if not part.authored or part.authored.effect != "default.fx" or not part.bones:
            raise ValueError("Unexpected material of the spark cloud")
        vertices = bytearray(part.vertices)
        for i, row in enumerate(prepare.BONES.iter_unpack(part.bones)):
            struct.pack_into("<2f", vertices, 40 * i + 24, *(.5 * (w >= .5) for w in row[4:6]))
        parts.append(replace(part, vertices=bytes(vertices),
                             authored=replace(part.authored, effect="diffuse.fx")))
    return _SPARKS + ".BM", names, parts


def _merge(parts: list[models.Part]) -> models.Part:
    """Parts with the same maps, sides and material as a single mesh."""
    vertices, indices, bones = bytearray(), bytearray(), bytearray()
    for part in parts:
        base = len(vertices) // 40
        ids = struct.unpack(f"<{len(part.indices) // 4}I", part.indices)
        indices += struct.pack(f"<{len(ids)}I", *(base + i for i in ids))
        vertices += part.vertices
        bones += part.bones
    return replace(parts[0], vertices=bytes(vertices), indices=bytes(indices), bones=bytes(bones))


def item_skins(table: bytes) -> list[str]:
    """SKIN of every inventory object of ITEMTABLE.SOX, once and ascending.

    A defeated enemy leaves the ItemSkin of the row of the object's ID on the ground.
    """
    _, columns, rows = struct.unpack_from(">3I", table)
    schema = [struct.unpack_from(">64sI", table, 12 + 68 * i) for i in range(columns)]
    at, result = 12 + 68 * 128, set()
    for _ in range(rows):
        at += 4  # Identifier of the row.
        for name, kind in schema:
            if kind != 1:
                at += 4
                continue
            end = at + 2 + int.from_bytes(table[at:at + 2], "big")
            if name.split(b"\0")[0] == b"ItemSkin":  # Padded with spaces after the NUL.
                skin = table[at + 2:end].decode("ascii").upper()
                if skin != "NONAME":
                    result.add(skin + ".SKIN")
            at = end
    if table[at:at + 5] != b"THEND":
        raise ValueError("Unsupported item table")
    return sorted(result)


def build(key: str, kind: int, archive, pack, texture, batches: list) -> Cinema:
    """Append the draws of every movie model of the mission to batches.

    kind is the unit type of the player. archive(suffix) returns an Archive of
    the mission or a global one and pack(filename) any other. A movie that
    cannot be covered completely raises, because the game's own picture is
    never shown instead.
    """
    cinema = Cinema()
    chars = archive("char_res")
    shared = [archive(s) for s in ("char_res", "res_weapons", "res1_res", "res2_res", "res3_res")]
    # The scene packs repeat some shared maps without their mip levels.
    maps = [archive(s) for s in ("char_tex", "tex_weapons", "res1_tex", "res2_tex", "res3_tex", "tex_init")]
    # SKIN -> role, SKIN of the wearer, files and maps.
    wanted: dict[str, tuple[int, str, dict[str, bytes], ChainMap]] = {}

    def want(skin, role, wearer, sources, images):
        files = {}

        def read(name):
            found = {source[name] for source in sources if name in source}
            if len(found) != 1:
                raise ValueError(f"{name}: {len(found)} different files in the packs of the scene")
            files[name], = found
            return files[name]

        read(models.materials(read(skin))[0])
        known = wanted.setdefault(skin, (role, wearer, files, images))
        if known[:3] != (role, wearer, files):
            raise ValueError(f"{skin} differs between movies")

    clips = {}
    for path, uses in _played(archive("res3_res")[key + ".BSTRG"]).items():
        if path == _ABSENT:
            cinema.absent.append(path)
            continue
        name = path.rsplit("\\", 1)[-1].removesuffix(".BSRTM")
        if name in cinema.scenes:
            raise ValueError(f"Two movies are called {name}")
        own = pack(name.lower() + "_pak_res.pak")
        sources = [*shared, own]
        images = ChainMap(*maps, pack(name.lower() + "_pak_tex.pak"))
        scene = rtm.load(own[name + ".BSRTM"])
        if scene.map != key + ".BSMAP":
            raise ValueError(f"{name} plays in {scene.map}")
        used = set()
        for actor in scene.actors:
            skins = [(actor.skin, BODY if actor.clip else RIGID, "")]
            skins += [(part, CLOTH, actor.skin) for part in actor.parts]
            if actor.equipped:
                if actor.clip:
                    raise ValueError(f"{name}: the equipped weapon {actor.name} has a skeleton")
                skins += [(skin, RIGID, "") for skin in _arms(kind)]
            for skin, role, wearer in skins:
                want(skin, role, wearer, sources, images)
                used.add(skin)
            if actor.clip:
                source = next((s for s in reversed(sources) if actor.clip in s), None)
                if source is None:
                    raise ValueError(f"{name}: missing {actor.clip}")
                clips.setdefault(actor.skin, {})[actor.clip] = source[actor.clip].upper()
        cinema.scenes[name] = dict(uses=uses, actors=len(scene.actors), models=sorted(used))
    common = archive("res_init")
    if _ARROW in common:
        # Its clip lists Bone01 first, the only joint that the mesh uses.
        want(_ARROW, BODY, "", [common], ChainMap(archive("tex_init")))

    source = next((s for s in shared if _SPARKS + ".SKIN" in s and _SPARKS + ".BA" in s), None)

    # Inventory objects on the ground. A movie may already hold one of the weapons.
    item_packs = [common, archive("res_weapons")]
    item_maps = ChainMap(archive("tex_weapons"), archive("tex_init"))
    for skin in item_skins(common["ITEMTABLE.SOX"]):
        if skin not in wanted:
            want(skin, RIGID, "", item_packs, item_maps)

    # Bodies first: a cloth piece looks for its anchor among the wearer's joints.
    ready = {}
    for skin, (role, wearer, files, images) in sorted(wanted.items(), key=lambda item: item[1][0]):
        loaded = army._parts(skin, files, images, {})
        parts = [part for part, _ in loaded.meshes]
        if role == RIGID:
            if any(part.bones for part in parts):
                raise ValueError(f"Skinned mesh in the rigid model {skin}")
            names = ("",)
        else:
            names = tuple(dict.fromkeys(bone.upper() for part in parts
                                        for bone in part.bone_names or (part.parent,)))
        anchor = None
        if role == CLOTH:
            body = SimpleNamespace(names=ready[wearer][1])
            held = Counter(joint for part in parts for joint in
                           army._remap(part, body, skin, chars, lambda text: None).values())
            anchor = held.most_common(1)[0][0]
        for name, clip in clips.get(skin, {}).items():
            missing = [joint for joint in names if joint.encode("ascii") + b"\0" not in clip]
            if missing:
                raise ValueError(f"{name} does not move {missing} of {skin}")
        ready[skin] = loaded, names, anchor
    if source is not None:
        model, names, parts = _sparks(source)
        maps_of = ChainMap(_WHITE)
        ready[_SPARKS + ".SKIN"] = SimpleNamespace(
            model=model, meshes=[(part, [(maps_of, _White.name)]) for part in parts]), names, None
        wanted[_SPARKS + ".SKIN"] = BODY, "", {}, maps_of

    for skin in sorted(ready):
        loaded, names, anchor = ready[skin]
        role, _, _, images = wanted[skin]
        first = len(batches)
        groups = {}
        for part, textures in loaded.meshes:
            if skin == _ARROW:
                part = prepare.both_faces(part)
            orb = None
            if part.authored and part.authored.effect in _DISTORTED:
                orb = _orb(part, images)
            if orb:
                part, textures, material = orb
            elif part.authored and part.authored.effect in _DISTORTED:
                if any(name.removesuffix(".DDS") + ".36T" not in images for name in _ORB.maps):
                    raise ValueError(f"No plain material for {skin}")
                part, textures = replace(part, authored=_ORB), [(images, name) for name in _ORB.maps]
                cinema.simplified.append(skin)
            if not orb:
                material = actor_material(part.authored)
            bones = (prepare.rigid(0, part) if role == RIGID
                     else prepare.skinning(part, SimpleNamespace(names=names), ""))
            key = tuple(image for _, image in textures), part.one_sided, material
            groups.setdefault(key, []).append(replace(part, bones=bones))
        for (textures, _, material), parts in groups.items():
            slots = [texture(next(source for source in images.maps
                                  if image.removesuffix(".DDS") + ".36T" in source), image)
                     for image in textures]
            mesh = _merge(parts)
            batches.append(prepare.Draw(prepare.ACTOR, prepare.shaded_vertices(mesh), mesh.indices,
                                        prepare.transform(), slots, mesh.bones, material))
        cinema.models.append(Model(skin, loaded.model, role, names, anchor, first,
                                   len(batches) - first))
    return cinema

"""Prepare the static surroundings of one campaign map for the Vulkan scene.

Sky, ground, grass, placed objects, water and lava, all read from the archives
of that map. Actors are prepared elsewhere.
"""

from __future__ import annotations

from collections import defaultdict
from dataclasses import dataclass, field
from functools import partial
import math
import re
import struct

from . import models, props, terrain
from .assets import named_rows, placed_rows, sections
from .materials import BUMPED, DIFFUSE, LAVA_STYLES, REFLECTIVE, SPECULAR, STYLES, PlacedMaterial, colours
from .prepare import PROP, SKY, TERRAIN, Draw, layered, placement, shaded_vertices, transform


# Draw kinds after the grass (4) and trail (5) that the renderer adds.
WATER, LAVA = 6, 7
_GROUP = 376

@dataclass
class Motion:
    """Authored animation of one batch. Units and time base are not decoded.

    For the record only: build() already encodes what the shaders use in the
    batch itself, reading the speeds as UV units per second.
    """
    batch: int  # index in the list given to build()
    effect: str
    parameters: dict[str, tuple[float, ...]]


@dataclass
class Environment:
    level: bytes
    origin: tuple[float, float, float]
    ground: terrain.Terrain
    atlas: int                          # grass texture, 0 on maps without grass
    sun: tuple[float, float, float]     # towards the sun
    direct: tuple[float, float, float]
    specular: tuple[float, float, float]
    ambient: tuple[float, float, float]
    fog: tuple[float, float, float, float, float]  # r, g, b, near, far
    omitted: list                       # [source, detail, instances] for the report
    motion: list[Motion] = field(default_factory=list)
    props: props.Table | None = None  # rows of the map that can change
    # One-based indices of the two common environment cubes.
    reflection: int = 0
    reflection1: int = 0


def lighting(level: bytes):
    """Return the sun direction, diffuse, specular, ambient and fog.

    The block stores ambient, diffuse and specular in that order: 0x820D19F0
    copies them and the map loader sends them as messages 1022, 1020 and 1021.
    """
    offsets = sections(level)
    block = level[offsets[9]:offsets[10]]
    if len(block) < 8:
        raise ValueError("Missing map light block")
    end = 8 + struct.unpack_from(">I", block, 4)[0]
    if not 148 <= end <= len(block):
        raise ValueError("Unsupported map light block")
    # The third map-light axis points downwards. Shading uses the direction to the sun.
    axis = struct.unpack_from(">3f", block, 44)
    if not all(map(math.isfinite, axis)) or abs(math.hypot(*axis) - 1) > .01:
        raise ValueError("Map light direction is not a unit vector")
    colours = []
    for at in (76, 92, 108):
        *colour, alpha = struct.unpack_from(">4f", block, at)
        if alpha != 1 or not all(0 <= c <= 4 for c in colour):
            raise ValueError(f"Unexpected map light colour at {at}")
        colours.append(tuple(colour))
    *colour, alpha = struct.unpack_from(">4f", block, 124)
    near, far = struct.unpack_from(">2f", block, 140)
    # A fog may start at -0 or barely below. The comparisons also reject NaN
    # and infinity.
    if (alpha != 1 or not all(0 <= c <= 1 for c in colour)
            or not (near > -.01 and far <= 1_000_000 and far - max(0., near) >= 1)):
        raise ValueError("Unexpected map fog")
    ambient, direct, specular = colours
    return tuple(-t for t in axis), direct, specular, ambient, (*colour, max(0., near), far)


def player_starts(level: bytes) -> list[tuple[float, float]]:
    """Centres of the start rectangles of the class 0 groups, in map order."""
    offsets = sections(level)
    start = offsets[8]
    version, count = struct.unpack_from(">2I", level, start)
    if version != 3 or start + 8 + _GROUP * count != offsets[9]:
        raise ValueError("Unsupported actor groups")
    result = []
    for base in range(start + 8, offsets[9], _GROUP):
        if struct.unpack_from(">i", level, base + 32)[0]:
            continue
        x0, z0, x1, z1 = struct.unpack_from(">4f", level, base + 12)
        if not all(map(math.isfinite, (x0, z0, x1, z1))):
            raise ValueError("Invalid player start")
        result.append(((x0 + x1) * .5, (z0 + z1) * .5))
    if not result:
        raise ValueError("No player group in the map")
    return result


def _load(source, skin_name: str, mesh: str | None = None):
    """Parts and materials of a SKIN. The mesh defaults to the same file name."""
    skin = source[skin_name]
    parts = models.load(source[mesh or skin_name.removesuffix(".SKIN") + ".BM"], skin)
    return parts, models.parse_skin(skin)[1]


def _animated(instances: bytes, speed, second=None) -> bytes:
    """Write one flow into the three zeros of every affine matrix.

    Floats 3 and 7 hold the UV speed of the first layer. Float 11 is 0, or the
    speed of the second layer as two thousandths biased by 2048, which stays
    exact in a float. The vertex shader restores the zeros before transforming.
    """
    code = 0
    if second is not None:
        steps = [round(v * 1000) + 2048 for v in second]
        if not all(0 <= step < 4096 for step in steps):
            raise ValueError("Second layer speed out of range")
        code = steps[0] * 4096 + steps[1]
    data = bytearray(instances)
    for at in range(0, len(data), 64):
        for index, value in ((3, speed[0]), (7, speed[1]), (11, code)):
            struct.pack_into("<f", data, at + 4 * index, value)
    return bytes(data)


def _sky(world, surfaces, texture, name, batches, result, alternate=None):
    parts, materials = _load(world, name)
    if alternate is not None:
        # At the second teleport in YW_IN the game changes the sky resource.
        # The geometry and per-layer speeds are identical in this pair.
        other, maps = alternate
        extra, styles = _load(other, "S_VZ_MY0_00.SKIN")
        if name != "S_FR_00.SKIN" or len(extra) != len(parts):
            raise ValueError("Unexpected sky pair in YW_IN")
    first = len(batches)
    for index, part in enumerate(parts):
        if not part.texture:
            result.omitted.append([name, part.name, 1])
            continue
        material = materials[part.material]
        slots = [texture(surfaces, part.texture)]
        u, _, *rest = material.params.get("uvanimation_position", (0., 0., 0., 0.))
        if any(rest):
            raise ValueError(f"Unsupported sky animation in {name}")
        second = None
        # Both sky effects scroll only horizontally, at the first speed. The
        # second map of the two-layer sky stays still over the first one. Its
        # zero speed is not None: a non-zero code is what enables the layer.
        if material.effect == "sky2.fx" and len(material.maps) > 1:
            slots.append(texture(surfaces, material.maps[1]))
            second = (0., 0.)
        if alternate is not None:
            replacement = extra[index]
            if (not replacement.texture or replacement.material < 0
                    or replacement.vertices != part.vertices or replacement.indices != part.indices):
                raise ValueError("Different sky geometry in YW_IN")
            style = styles[replacement.material]
            if (style.effect != "sky1.fx" or material.effect != style.effect
                    or style.params != material.params or len(style.maps) != 1 or len(material.maps) != 1):
                raise ValueError("Different sky animation in YW_IN")
            # Slot 1 is the second cloud layer. Slot 2 normally repeats slot 0.
            slots.extend([slots[0], texture(maps, replacement.texture)])
        if "uvanimation_position" in material.params:
            result.motion.append(Motion(len(batches), material.effect, {
                "uvanimation_position": material.params["uvanimation_position"]}))
        batches.append(Draw(SKY, part.vertices, part.indices,
                            _animated(transform(), (u, 0.), second), slots))
    if len(batches) == first:
        raise ValueError(f"No textured sky part in {name}")


def _bump_normal(surfaces, material):
    # The third authored map of the Bump*.fx family binds normalSampler. The
    # scene lightmap is a sampler of the effect, not a material texture.
    if STYLES.get(material.effect) not in BUMPED or len(material.maps) < 3:
        return None
    normal = material.maps[2]
    if normal in material.maps[:2] or not normal.endswith(".DDS") or normal.startswith("CUBEMAP"):
        return None
    name = normal.removesuffix(".DDS") + ".36T"
    if name not in surfaces:
        return None
    payload = surfaces[name]
    if len(payload) <= 4096:
        return None
    _, layout, _, _, _, shape = struct.unpack_from(">6I", payload, 24)
    # The installed normal is a single BC1 2D image, with swap16 storage.
    # The scene texture decoder checks the remaining layout and payload.
    if ((layout & 63) == 18 and (layout >> 6 & 3) == 1 and not (layout & (1 << 10))
            and (shape >> 9 & 3) == 1):
        return normal
    return None


def _surface(surfaces, texture, name, part, material):
    """Texture slots and placed material of a mesh."""
    if material.blend not in (0, 1) or not 0 <= material.opacity <= 1:
        raise ValueError(f"Invalid blend marker or opacity in {name}")
    translucent = material.blend == 1
    opacity = material.opacity if translucent else 1.
    power = 0.
    if material.effect in SPECULAR:
        exponent = material.params.get("specularpower", (0.,))[0]
        if 0 < exponent <= 128:
            power = exponent
            if (len(material.maps) < 2 or material.maps[0] != part.texture
                    or material.maps[1] == part.texture or not material.maps[1].endswith(".DDS")
                    or material.maps[1].startswith("CUBEMAP")):
                raise ValueError(f"Missing distinct specular map in {name}")
    style = STYLES.get(material.effect, DIFFUSE)
    if material.effect.startswith("magma") and (style not in LAVA_STYLES or not power):
        raise ValueError(f"Unsupported lava material in {name}")
    if style > DIFFUSE and not power:
        # A prop without a supported second map still has diffuse lighting.
        style = DIFFUSE
    p = material.params
    strength, fog_scale = 0., 1.
    if style in REFLECTIVE:
        strength = p.get("reflectpower", (1.,))[0]
    elif style == 7:
        strength = p.get("morph_weight", (80.,))[0]
        fog_scale = p.get("uvanimation_rotation", (1.,))[0]
    placed = PlacedMaterial(translucent, opacity, power, style, *colours(material, style),
                            strength, fog_scale)

    if material.effect.startswith("magma"):
        # Authored order: colour, specular and, for the swaying kind, alpha.
        return tuple(texture(surfaces, image) for image in material.maps
                     if not image.startswith("CUBEMAP")), placed
    slots = [texture(surfaces, part.texture)]
    if power:
        slots.append(texture(surfaces, material.maps[1]))
    normal = _bump_normal(surfaces, material) if style in BUMPED else None
    if normal is not None:
        slots.append(texture(surfaces, normal))
    return tuple(slots), placed


def _props(world, physics, surfaces, texture, level, batches, result):
    skins = props.catalogue(world["SKINLIST.DAT"])
    names = named_rows(level)
    groups = defaultdict(bytearray)
    live = []
    for ordinal, (key, *place) in enumerate(placed_rows(level)):
        skin, root = skins[key], placement(*place)
        if skin.subtype == 6:
            # The game creates no object for these rows.
            result.omitted.append([skin.name, "subtype 6", 1])
        elif skin.live:
            live.append((ordinal, skin, place[0], root))
        else:
            # The spare W of the first column. Lava keeps its scroll there. 4 marks
            # an object that casts no shadow: trees, plants and rocks have theirs
            # baked in the light map (object+196, 0x822AD078). That field starts at
            # 0 (0x8226D628) and only the rows with an object of their own receive
            # word 9 in it (message 11). The rows without one (attenuation 1,
            # 0x820E1F58) never cast.
            fade = skin.attenuation(bool(names.get(ordinal)))
            casts = skin.shadow and fade != 1
            code = struct.pack("<f", fade + (0 if casts else 4))
            # The reader takes the shadow of a batch from its first instance.
            groups[skin.name, bool(casts)] += root[:12] + code + root[16:]
    result.props = props.Table(ordinal + 1)
    for (name, _), instances in groups.items():
        parts, materials = _load(world, name)
        for part in parts:
            # Booking meshes and the box of EMPTY.SKIN are authored to draw
            # nothing. They are not holes in the scene.
            if part.reserved:
                continue
            if not part.texture:
                result.omitted.append([name, part.name, len(instances)//64])
                continue
            material = materials[part.material]
            slots, placed = _surface(surfaces, texture, name, part, material)
            if not material.effect.startswith("magma"):
                for piece, drawn in layered(part, placed):
                    batches.append(Draw(PROP, shaded_vertices(piece), piece.indices, bytes(instances),
                                        list(slots), material=drawn))
                continue
            result.motion.append(Motion(len(batches), material.effect, {
                key: value for key, value in material.params.items()
                if key.startswith("uvanimation_") or key == "morph_weight"}))
            position = material.params.get("uvanimation_position", (0., 0., 0., 0.))
            scale = material.params.get("uvanimation_scale", (1., 1., 1., 1.))
            # Magma_sway scrolls the specular layer. The alpha mask stays fixed.
            swaying = material.effect == "magma_sway.fx" and len(slots) > 2
            # The two spare colour words carry the UV scale of each layer.
            vertices = bytearray(part.vertices)
            for at in range(32, len(vertices), 40):
                struct.pack_into("<4e", vertices, at, *scale)
            batches.append(Draw(LAVA, bytes(vertices), part.indices,
                                _animated(instances, position[:2],
                                          position[2:] if swaying else None), list(slots),
                                material=placed))

    def surface(name, part, material):
        if material.effect.startswith("magma"):
            raise ValueError(f"Unsupported lava on live object {name}")
        return _surface(surfaces, texture, name, part, material)

    props.build(world, physics, partial(_load, world), surface, live, skins, batches, result)


def _water(key, archive, texture, batches, result):
    water = archive("res3_res")
    pattern = re.compile(re.escape(key) + r"_W([0-9]+)\.SKIN")
    found = sorted((int(match[1]), match[0]) for match in map(pattern.fullmatch, water.index)
                   if match)
    if not found:
        return
    surfaces, shared = archive("res3_tex"), archive("tex_init")
    for _, name in found:
        # Maps of one family share a mesh: only the SKIN header names it.
        parts, materials = _load(water, name, models.parse_skin(water[name])[0])
        for part in parts:
            if not part.texture:
                result.omitted.append([name, part.name, 1])
                continue
            material = materials[part.material]
            values = (*material.params.get("noisepower", ()),
                      *material.params.get("waterspeed", ()))
            if (material.effect != "ocean.fx" or len(material.maps) != 2
                    or material.maps[1] != "WAVES.DDS" or len(values) != 2
                    or not all(0 <= v <= 10 for v in values)):
                raise ValueError(f"Unsupported water material in {name}")
            # Water has no vertex colours. The two uint slots carry its own
            # parameters as float bits: diffuse = noise, emissive = speed.
            vertices = bytearray(part.vertices)
            for at in range(32, len(vertices), 40):
                struct.pack_into("<2f", vertices, at, *values)
            batches.append(Draw(WATER, bytes(vertices), part.indices, transform(),
                                [texture(surfaces, material.maps[0]),
                                 texture(shared, material.maps[1])]))


def build(key: str, archive, texture, bif: str, batches: list) -> Environment:
    """Append the sky, ground, object, water and lava batches of one map.

    key is the upper-case map name without extension. archive(suffix) returns
    an Archive of that map, or the shared "tex_init". texture(archive, name)
    returns the scene index of a ".DDS" name.
    """
    world, surfaces = archive("res1_res"), archive("res1_tex")
    level = world[key + ".BSMAP"]
    strings = terrain.environment_strings(level)
    sun, direct, specular, ambient, fog = lighting(level)
    ground = terrain.load(level, bif)
    starts = player_starts(level)
    x, z = starts[0]
    result = Environment(level, (x, ground.height_at(x, z), z), ground, 0,
                         sun, direct, specular, ambient, fog, [])
    if len(starts) > 1:
        result.omitted.append(["origin", "other player groups", len(starts) - 1])
    if sun[1] <= 0:
        # Authored like this. The renderer decides how to light such a map.
        result.omitted.append(["light", "sun below the horizon", 0])

    alternate = (archive("res2_res"), archive("res2_tex")) if key == "YW_IN" else None
    _sky(world, surfaces, texture, strings[0].upper(), batches, result, alternate)
    batches.append(Draw(TERRAIN, ground.vertices, ground.indices, transform(),
                        [texture(surfaces, name)
                         for name in [*ground.tiles, ground.blend, strings[5]]]))
    # Maps without grass may name an atlas that they do not ship, or none.
    if ground.grass:
        result.atlas = texture(surfaces, ground.atlas)
    _props(world, archive("res3_res"), surfaces, texture, level, batches, result)
    # Actors come later and use both cubes in every map.
    shared = archive("tex_init")
    result.reflection = 1 + texture(shared, "CUBEMAP.DDS")
    result.reflection1 = 1 + texture(shared, "CUBEMAP1.DDS")
    _water(key, archive, texture, batches, result)
    return result

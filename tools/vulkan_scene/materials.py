"""Material records shared by the placed objects and the actors of one map."""

from __future__ import annotations

from dataclasses import dataclass
import struct

from . import models


# Stored as the upper bits of the record flags.
STYLES = {name + ".fx": index for index, name in enumerate((
    "ambient", "diffuse", "specular", "bump", "reflect", "magma", "magma_sway",
    "reflect_specular", "bumpreflect", "bumpreflect_specular", "specular_morph", "reflect_morph"), 1)}
DIFFUSE = 2
LAVA_STYLES = (6, 7)
BUMPED = (4, 9, 10)
REFLECTIVE = (5, 8, 9, 10, 12)
# The installed materials in these families bind both SpecularPower and an RGB mask.
SPECULAR = frozenset(effect for effect, style in STYLES.items() if style > DIFFUSE)
_RECORD = struct.Struct("<I16f")
_WHITE = (1., 1., 1., 1.)
# The last map of a reflective material names one of the two cubes of tex_init.
# A few actor materials leave that name empty and get no reflection.
_CUBES = {"CUBEMAP.DDS": 0., "CUBEMAP1.DDS": 1., "": 2.}


@dataclass(frozen=True)
class PlacedMaterial:
    translucent: bool
    opacity: float
    specular_power: float
    style: int
    ambient: tuple[float, ...]
    diffuse: tuple[float, ...]   # W: bumppower
    specular: tuple[float, ...]  # W: reflection cube, see _CUBES
    strength: float              # reflectpower, or the sway of Magma_sway
    fog_scale: float

    def pack(self) -> bytes:
        return _RECORD.pack(int(self.translucent) | self.style << 1, self.opacity, self.specular_power,
                            *self.ambient, *self.diffuse, *self.specular, self.strength, self.fog_scale)


def colours(material: models.Material, style: int):
    """Ambient, diffuse and specular of a record, with their two spare words."""
    p = material.params
    bump = p.get("bumppower", (1.,))[0] if style in BUMPED else 0.
    cube = 2.
    if style in REFLECTIVE:
        name = material.maps[-1] if len(material.maps) > 2 else None
        if name not in _CUBES:
            raise ValueError(f"Missing reflection cube: {name}")
        cube = _CUBES[name]
    return (p.get("materialambient", _WHITE), (*p.get("materialdiffuse", _WHITE)[:3], bump),
            (*p.get("materialspecular", _WHITE)[:3], cube))


def actor_material(material: models.Material | None) -> PlacedMaterial:
    """The authored material of an actor, weapon or shot.

    Hair keeps its cutout, so neither the blend marker nor an opacity above one
    reaches the scene.
    """
    if material is None:
        raise ValueError("Actor mesh without a SKIN material")
    style = STYLES.get(material.effect)
    if style is None or style in LAVA_STYLES:
        raise ValueError(f"Unsupported actor effect {material.effect}")
    p = material.params
    power = 0.
    if style > DIFFUSE:
        power = p.get("specularpower", (0.,))[0]
        maps = material.maps[:3 if style in BUMPED else 2]
        if (not 0 < power <= 128 or len(maps) < (3 if style in BUMPED else 2)
                or not all(name.endswith(".DDS") and not name.startswith("CUBEMAP") for name in maps)):
            raise ValueError(f"Incomplete actor material {material.effect}")
    strength = p.get("reflectpower", (1.,))[0] if style in REFLECTIVE else 0.
    return PlacedMaterial(False, 1., power, style, *colours(material, style), strength, 1.)

"""Gather the static geometry of the rigid FXMeshFlat effects for the particle pack.

A part is named by its SKIN entry, its BM and its ordinal inside the BM. The pack
only keeps geometry and the texture of each part. Material colour and draw state
are the guest's.
"""

import math
import struct

from . import models
from .assets import Archive


_EFFECT = "fxmeshflat.fx"  # Only the base effect: the animated variants move vertices or UV.
_MAX_TEXTURES, _MAX_GEOMETRIES, _MAX_BINDINGS = 128, 128, 192
_MAX_VERTICES, _MAX_INDICES = 8192, 65535
_VERTEX = struct.Struct("<8fII")  # models.Part.vertices


class RigidMeshes:
    """Bindings and textures of every mission; any difference between two packs is an error."""

    def __init__(self):
        self.textures = {}   # Texture name without extension -> .36T entry, filled by the caller.
        self._bindings = {}  # (SKIN, BM, part) -> (vertices, indices, texture name)
        self._skins = {}     # SKIN -> its own bindings

    def scan(self, owner: Archive, holders: tuple) -> set:
        """Bind the FXMeshFlat parts of the SKIN entries of owner.

        holders are all the resource packs that may hold their BM, owner among
        them. Returns the texture names these parts need.
        """
        wanted = set()
        for name in owner.index:
            if not name.endswith(".SKIN"):
                continue
            skin = owner[name]
            # Other SKIN entries are not parsed: they may carry parameters that
            # models does not know.
            if _EFFECT.encode("ascii") not in skin.lower():
                continue
            try:
                rows = _skin_rows(name, skin, holders)
            except (ValueError, KeyError, IndexError, struct.error) as error:
                raise ValueError(f"Invalid effect mesh {name}: {error}") from error
            if not rows:
                continue
            if self._skins.setdefault(name, rows) != rows:
                raise ValueError(f"Effect mesh {name} differs between packs")
            self._bindings.update(rows)
            wanted.update(texture for _, _, texture in rows.values())
        return wanted

    def tables(self) -> tuple[list, list, list]:
        """Texture names, geometries and bindings, checked against the limits of the pack.

        A geometry is (vertices, indices). A binding is (SKIN, BM, part, geometry
        index, texture index), and the bindings are sorted by their key.
        """
        names = sorted(self.textures)
        texture_index = {name: i for i, name in enumerate(names)}
        geometries, slots, rows = [], {}, []
        for key, (vertices, indices, texture) in sorted(self._bindings.items()):
            geometry = vertices, indices
            if geometry not in slots:
                _check_geometry(key, vertices, indices)
                slots[geometry] = len(geometries)
                geometries.append(geometry)
            rows.append((*key, slots[geometry], texture_index[texture]))
        if not (1 <= len(names) <= _MAX_TEXTURES and 1 <= len(geometries) <= _MAX_GEOMETRIES
                and 1 <= len(rows) <= _MAX_BINDINGS):
            raise ValueError(f"Effect mesh limits exceeded: {len(names)} textures, "
                             f"{len(geometries)} geometries, {len(rows)} bindings")
        return names, geometries, rows


def _skin_rows(name: str, skin: bytes, holders: tuple) -> dict:
    mesh, materials = models.parse_skin(skin)
    wanted = {i for i, material in enumerate(materials) if material.effect == _EFFECT}
    if not wanted:
        return {}
    bm_name = mesh if mesh.endswith(".BM") else mesh + ".BM"
    found = {holder[bm_name] for holder in holders if bm_name in holder}
    if len(found) != 1:
        raise ValueError(f"{len(found)} different contents for {bm_name}")
    rows, used = {}, set()
    for ordinal, part in enumerate(models.load(found.pop(), skin)):
        if part.material not in wanted:
            continue
        maps = materials[part.material].maps
        if part.bones or len(maps) != 1:
            raise ValueError(f"part {ordinal} is not a rigid mesh with one map")
        rows[name, bm_name, ordinal] = part.vertices, part.indices, maps[0].removesuffix(".DDS")
        used.add(part.material)
    if used != wanted:
        raise ValueError("an FXMeshFlat material has no part")
    return rows


def _check_geometry(key: tuple, vertices: bytes, indices: bytes) -> None:
    count, corners = len(vertices) // _VERTEX.size, len(indices) // 4
    if not (1 <= count <= _MAX_VERTICES and 3 <= corners <= _MAX_INDICES and corners % 3 == 0):
        raise ValueError(f"Unsupported effect mesh size of {key}: {count} vertices, "
                         f"{corners} indices")
    # models.load already keeps every index below the vertex count.
    if not all(math.isfinite(value) for vertex in _VERTEX.iter_unpack(vertices)
               for value in vertex[:8]):
        raise ValueError(f"Non finite vertex in effect mesh {key}")

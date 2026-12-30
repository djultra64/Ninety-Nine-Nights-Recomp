"""Prepare the live attack trails of the playable heroes from the private install.

prepare writes the N3VKT005 file, with Inphyy's swords. prepare_player writes the
file of another class: its named and default textures and the blade anchors of each
weapon object. Those weapon meshes are already in the mission scene.
"""

import argparse
import hashlib
import json
import math
from pathlib import Path
import struct
from tempfile import NamedTemporaryFile

from . import player
from .assets import Archive, publish
from .materials import actor_material
from .models import load, materials
from .prepare import ACTOR, Draw, rigid, shaded_vertices, transform


# An unbound selector can use the emitter default, even on three-texture classes.
_FALLBACK = "FX0080_SWORDTRAIL_X_01"
# Unit type: PH pack prefix, blades per weapon, textures of signal kinds 0, 1 and 2.
_TRAILS = {
    1001: ("ph_as", 1, ("ASPHARR_SWORDTRAIL01", "ASPHARR_SWORDTRAIL02", _FALLBACK)),
    1003: ("ph_kl", 1, ("KLARRANN_SWORDTRAIL01", "KLARRANN_SWORDTRAIL02", _FALLBACK)),
    1005: ("ph_my", 2, ("MYIFEE_SWORDTRAIL01", "MYIFEE_SWORDTRAIL02",
                        "MYIFEE_SWORDTRAIL03", _FALLBACK)),
    1006: ("ph_dw", 1, ("DWINGVATT_SWORDTRAIL01", "DWINGVATT_SWORDTRAIL02",
                        "DWINGVATT_SWORDTRAIL03", _FALLBACK)),
}
# Dwingvatt's W11 to W13 carry no markers and leave no trail.
_UNMARKED = "C_DP_GB1_W"


def _payload(out, data):
    out.write(struct.pack("<I", len(data)))
    out.write(data)


def _publish(destination: Path, write) -> str:
    """Create a complete new file, never replace one, and return its SHA-256."""
    destination.parent.mkdir(parents=True, exist_ok=True)
    tmp = None
    try:
        with NamedTemporaryFile(dir=destination.parent, delete=False) as out:
            tmp = Path(out.name)
            write(out)
        publish(tmp, destination)
    finally:
        if tmp is not None:
            tmp.unlink(missing_ok=True)
    with destination.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def _sword(out, number, weapons, metals):
    name = f"C_LP_KF_W{number}"
    parts = load(weapons[name + ".BM"], weapons[name + ".SKIN"])
    points = []
    for label in ("booking00", "booking01"):
        marker, = (p for p in parts if p.name.lower() == label and not p.texture)
        points.append(struct.unpack_from("<3f", marker.vertices))
    if not 1 < math.dist(*points) < 1000:
        raise ValueError(f"Unexpected sword trail anchors for {name}")
    out.write(struct.pack("<6f", *points[0], *points[1]))
    if number == 3:  # The V4 map already carries this model and its textures.
        return
    _payload(out, metals[name + ".36T"])
    _payload(out, metals[name + "_SPEC.36T"])
    blade, guard = (p for p in parts if p.texture)
    for part in (blade, guard):
        if part.authored.maps[:2] != (name + ".DDS", name + "_SPEC.DDS") or part.authored.effect.startswith("bump"):
            raise ValueError(f"Unexpected material for {name}")
        material = actor_material(part.authored)
        # Local texture indices. The loader supplies the placement from V4.
        Draw(ACTOR, shaded_vertices(part), part.indices, transform(),
             [0, 1], rigid(75, part)).write(out)
        # The same record as in a campaign map, without the batch index.
        out.write(material.pack())


def _blades(name, weapons, count):
    """Base and tip of each blade of one weapon model: markers 00/01, then 02/03."""
    skin = weapons[name.removesuffix(".BM") + ".SKIN"]
    # The same resolution player.build uses, so both files name the same model.
    if materials(skin)[0].upper() != name:
        raise ValueError(f"Unexpected model for {name}")
    markers = {}
    for part in load(weapons[name], skin):
        label = part.name.lower()
        if label.startswith("booking") and not part.texture:
            if label in markers:
                raise ValueError(f"Duplicate sword trail anchor in {name}")
            markers[label] = struct.unpack_from("<3f", part.vertices)
    labels = [f"booking{i:02}" for i in range(2 * count)]
    if sorted(markers) != labels:
        raise ValueError(f"Unexpected sword trail anchors for {name}")
    blades = []
    for base, tip in zip(labels[::2], labels[1::2]):
        points = markers[base], markers[tip]
        if (not 1 < math.dist(*points) < 1000
                or not all(abs(v) < 2000 for point in points for v in point)):
            raise ValueError(f"Unexpected sword trail anchors for {name}")
        blades.append(struct.pack("<6f", *points[0], *points[1]))
    return blades


def prepare(data: Path, destination: Path) -> dict:
    pack = data / "PackedResources"
    weapons = Archive(pack / "res_weapons.pak")
    metals = Archive(pack / "tex_weapons.pak")
    images = Archive(pack / "vf_in_res2_tex.pak")

    def write(out):
        out.write(b"N3VKT005")
        for i in range(1, 4):
            _payload(out, images[f"INPHYY_SWORDTRAIL{i:02}.36T"])
        for i in range(1, 9):
            _sword(out, i, weapons, metals)

    digest = _publish(destination, write)
    return {"sha256": digest, "weapons": weapons.sha256, "metals": metals.sha256,
            "textures": images.sha256}


def has_profile(kind: int) -> bool:
    return kind in _TRAILS


def prepare_player(data: Path, destination: Path, kind: int) -> dict:
    """Write the N3VKT003 or N3VKT004 trail file of one unit type: 1001, 1003, 1005 or 1006."""
    if kind not in _TRAILS:
        raise ValueError(f"No sword trail profile for unit type {kind}")
    prefix, count, textures = _TRAILS[kind]
    pack = data / "PackedResources"
    weapons = Archive(pack / "res_weapons.pak", identical=True)
    images = Archive(pack / f"{prefix}_res2_tex.pak", identical=True)
    names = player.trail_weapons(kind)

    def write(out):
        version = b"N3VKT004" if len(textures) == 4 else b"N3VKT003"
        out.write(struct.pack("<8sII", version, kind, len(names)))
        for texture in textures:  # Shader order, complete even when two are equal.
            key = texture + ".36T"
            if key not in images:
                raise ValueError(f"Missing sword trail texture {key}")
            image = images[key]
            if not 4096 < len(image) <= 2 << 20:
                raise ValueError(f"Unsupported texture size for {key}")
            out.write(struct.pack("<64s", key.encode("ascii")))
            _payload(out, image)
        for name in names:
            blades = _blades(name, weapons, 0 if name.startswith(_UNMARKED) else count)
            out.write(struct.pack("<64sI", name.encode("ascii"), len(blades)))
            out.write(b"".join(blades))

    digest = _publish(destination, write)
    return {"sha256": digest, "weapons": weapons.sha256, "textures": images.sha256}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("data", type=Path)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    print(json.dumps(prepare(args.data, args.destination), indent=2))

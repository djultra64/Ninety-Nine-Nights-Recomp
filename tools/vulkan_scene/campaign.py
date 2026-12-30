"""Prepare private Vulkan mission files from the player's local installation.

The briefing tables supply all selectable missions, including the extra route.
The epilogues and the tutorial, which have no briefing, are prepared as well.
Each gzip stream contains one independently loadable N3VKS011 scene. Nothing
is read back into the game by filename from guest memory.
"""
from __future__ import annotations

import argparse
from collections import Counter
from concurrent.futures import ProcessPoolExecutor
from functools import lru_cache
import gzip
import hashlib
import io
import json
from pathlib import Path
import struct
from tempfile import NamedTemporaryFile

from . import army, army_data, catalog, cinema, environment, particles, player, prepare, props, trail
from .assets import Archive, publish, sections
from .materials import REFLECTIVE

_COMMON = {"res_init", "tex_init", "res_weapons", "tex_weapons"}
_FORMAT = "N3VKS011"
_HEADER = struct.Struct("<8s7I8f")
_GROUP = struct.Struct(">94i")
_U32 = struct.Struct("<I")
_MAX_BYTES = 512 << 20  # The reader stops at this expanded size.


@lru_cache(maxsize=len(_COMMON))
def _shared(path: Path):
    return Archive(path, identical=True)


def _name(value: str, suffix: str) -> bytes:
    raw = value.upper().encode("ascii")
    if (not 0 < len(raw) < 64 or not raw.endswith(suffix.encode("ascii"))
            or not all(32 <= b <= 126 and b not in b"/\\" for b in raw)):
        raise ValueError(f"Invalid asset name {value!r}")
    return raw


def _materials(batches) -> dict:
    return {i: batch.material for i, batch in enumerate(batches) if batch.material is not None}


def _write_profile(out, mission, world, batches, hero, troops, movies, rigs, first_troop):
    """V6 extends the V5 rig catalogue with SKIN names and breakable pieces.

    The map header carries its fog (r, g, b, near, far) after the two lights.
    """
    for rig in rigs:
        joints = rig.socket_joints()
        if len(joints) > 32 or rig.size > 512:
            raise ValueError("Rig exceeds the live pose limits")
        out.write(struct.pack(f"<2I{len(joints)}I", rig.clip.bones, len(joints), *joints))

    start, end = sections(world.level)[8:10]
    version, count = struct.unpack_from(">II", world.level, start)
    if version != 3 or start + 8 + count * _GROUP.size != end or not 1 <= count <= 1024:
        raise ValueError("Invalid groups for the mission profile")
    out.write(struct.pack("<8s11fI", mission.name.encode("ascii"), *world.direct, *world.ambient,
                          *world.fog, count))
    # Keep the original variant distribution without a digest in the frame loop.
    total = 0
    for index in range(count):
        row = _GROUP.unpack_from(world.level, start + 8 + index * _GROUP.size)
        slots = min(4096, max(1, row[14]) * max(1, row[15]) + int(row[23] != -1))
        total += slots
        if total > 65536:
            raise ValueError("Excessive authored slot count")
        out.write(struct.pack("<II", row[1] & 0xffffffff, slots))
        for slot in range(slots):
            out.write(hashlib.sha256(struct.pack(">II", index, slot)).digest())

    out.write(_U32.pack(len(troops.types)))
    for kind, actor_class, joints, rig, skeleton in troops.types:
        suffix = ".BM" if kind in troops.bones or kind in army.RIGID_KINDS else ".BA"
        out.write(struct.pack("<4I64s", kind, actor_class, joints, rig, _name(skeleton, suffix)))
    out.write(struct.pack("<64s64sII", _name(hero.model, ".BM"), _name(hero.skeleton, ".BA"),
                          hero.type, len(hero.pieces)))
    for model, first, joints, parent in hero.pieces:
        out.write(struct.pack("<64s3I", _name(model, ".BM"), first, joints, parent))
    out.write(_U32.pack(len(hero.weapons)))
    for weapon in hero.weapons:
        out.write(struct.pack("<64s", _name(weapon, ".BM")))
    out.write(struct.pack("<II", first_troop, len(troops.bindings)))
    for i, binding in enumerate(troops.bindings, first_troop):
        if binding[0] != i:
            raise ValueError("Missing or duplicate troop batch")
        out.write(struct.pack("<5I", *binding))
    # V6 records the material choices in exactly the same order as the
    # instance ranges, including the gaps left by single-choice pieces.
    for kind, *_ in troops.types:
        mask = sum(1 << i for i, choices in enumerate(troops.skins[kind]) if choices)
        out.write(_U32.pack(mask))
        for choices in troops.skins[kind]:
            for skin in choices:
                out.write(struct.pack("<64s", _name(skin, ".SKIN")))
    # V10 replaces the pickup table of V7 with every row that can change.
    world.props.write(out)

    # The first two factors map world XZ to the baked lighting texture.
    # Batch indices precede the grass and effects appended at load time.
    # V11 adds the second reflection cube and the materials of the actors.
    materials = _materials(batches)
    out.write(struct.pack("<4f2f3I", *world.specular, 1.,
                          1. / (world.ground.width * 200.), 1. / (world.ground.height * 200.),
                          world.reflection, world.reflection1, len(materials)))
    for batch, material in materials.items():
        out.write(_U32.pack(batch) + material.pack())
    _write_cloth(out, troops, first_troop)
    _write_cinema(out, movies, first_troop + len(troops.bindings))
    return count


def _write_cloth(out, troops: army.Army, first_troop: int):
    """V9 appends live palette indices to the complete V8 profile."""
    if len(troops.cloth_parts) > 5:
        raise ValueError("Too many live cloth pieces")
    out.write(_U32.pack(len(troops.cloth_parts)))
    for cloth in troops.cloth_parts:
        if not 1 <= len(cloth.joints) <= 64 or len(cloth.batches) != 2:
            raise ValueError("Invalid live cloth layout")
        out.write(struct.pack("<III64s64sII", cloth.kind, cloth.piece, 0,
                              _name(cloth.model, ".BM"), _name(cloth.skin, ".SKIN"),
                              len(cloth.joints), len(cloth.batches)))
        for name in cloth.joints:
            out.write(struct.pack("<64s", _name(name, "")))
        for batch, vertices, slots in cloth.batches:
            offset = batch - first_troop
            if (not 0 <= offset < len(troops.bindings)
                    or troops.bindings[offset] != (batch, cloth.kind, cloth.piece, 0, 1)
                    or not 1 <= vertices <= 8192 or len(slots) != vertices * 8):
                raise ValueError("Invalid live cloth batch")
            out.write(struct.pack("<II", batch, vertices))
            out.write(slots)


def _write_cinema(out, movies: cinema.Cinema, first: int):
    """V10 ends with the models of the real-time movies, ascending by SKIN."""
    out.write(_U32.pack(len(movies.models)))
    last = b""
    for model in movies.models:
        skin = _name(model.skin, ".SKIN")
        if skin <= last or model.first_batch != first or model.batches < 1:
            raise ValueError("Invalid movie model order")
        last = skin
        first += model.batches
        out.write(struct.pack("<64s64s5I", skin, _name(model.model, ".BM"), model.flags, len(model.joints),
                              0xffffffff if model.anchor is None else model.anchor,
                              model.first_batch, model.batches))
        for joint in model.joints:
            out.write(struct.pack("<64s", _name(joint, "") if joint else b""))


def _write_scene(out, mission, images, batches, world, hero, troops, movies, rigs, first_troop):
    bones = sum(r.size * r.phases for r in rigs)
    grass = world.ground.grass
    if (not 1 <= len(images) <= 1024 or not 1 <= len(batches) <= 4096
            or not 1 <= len(rigs) <= 32 or bones > army.MAX_PALETTE
            or len(grass) % 48 or len(grass) // 48 > 1_000_000
            or first_troop + len(troops.bindings) + sum(m.batches for m in movies.models) != len(batches)
            or any(len(m.joints) > bones for m in movies.models)):
        raise ValueError("Scene exceeds the mission layout")
    out.write(_HEADER.pack(_FORMAT.encode("ascii"), len(images), len(batches), len(grass) // 48, world.atlas,
                           len(rigs), bones, prepare.RATE, *world.origin, 1., *world.sun, 0.))
    for source, name in images:
        payload = source[name]
        if not 4096 < len(payload) <= 32 << 20:
            raise ValueError(f"Unsupported texture size for {name}")
        out.write(_U32.pack(len(payload)))
        out.write(payload)
    for batch in batches:
        batch.write(out)
    out.write(grass)
    for rig in rigs:
        rig.write(out)
    return _write_profile(out, mission, world, batches, hero, troops, movies, rigs, first_troop)


def _props_report(table: props.Table) -> dict:
    kinds = Counter(row.kind for row in table.rows)
    return dict(total=table.count, live=len(table.rows),
                **{name: kinds[kind] for kind, name in props.CLASSES.items()},
                models=len(table.models), broken_models=len({row.broken for row in table.rows} - {props.NONE}),
                pieces=len(table.pieces), kept_pieces=sum(p.keep for p in table.pieces),
                matrices=len(table.matrices))


def prepare_mission(data: Path, directory: Path, entry: catalog.Mission) -> dict:
    """Resolve every resource before publishing a new scene, never replace one."""
    key = catalog.map_name(entry.name)
    destination = directory / (key.lower() + ".n3scene")
    if destination.exists():
        raise FileExistsError(destination)
    packs = data / "PackedResources"
    sources, images, opened = {}, {}, {}
    batches = []

    def pack(filename):
        if filename not in opened:
            source = opened[filename] = Archive(packs / filename, identical=True)
            sources[filename] = source.sha256
        return opened[filename]

    def archive(suffix):
        if suffix not in _COMMON:
            return pack(f"{key.lower()}_{suffix}.pak")
        source = _shared(packs / f"{suffix}.pak")
        sources[f"{suffix}.pak"] = source.sha256
        return source

    def texture(source, name):
        stored = name.upper().removesuffix(".DDS") + ".36T"
        if stored not in source:
            raise ValueError(f"Missing texture {stored}")
        return images.setdefault((source, stored), len(images))

    for name in ("billboardgrassinfo.bif", "partstable.txt"):
        sources[name] = hashlib.sha256((data / name).read_bytes()).hexdigest()
    bif = (data / "billboardgrassinfo.bif").read_text(encoding="ascii")
    world = environment.build(key, archive, texture, bif, batches)
    hero = player.build(entry.campaign, world.origin, archive("char_res"), archive("char_tex"),
                        archive("res_weapons"), archive("tex_weapons"), texture, batches,
                        archive=archive)
    rigs = [hero.rig]
    first_troop = len(batches)
    troops = army.build(data, world.level, archive, texture, batches, rigs,
                        throws=hero.weapons if hero.type == 1004 else ())
    movies = cinema.build(key, hero.type, archive, pack, texture, batches)
    required, _ = army_data.mission_kinds(world.level)
    ready = {t[0] for t in troops.types}
    # The roster can switch jobs after the map loaded. A scene that can draw
    # both ordinary units but lacks the mixed role would freeze at that point.
    jobs = {kind for kind, (source, target) in army.SECOND_JOBS.items()
            if source in ready and target in ready}
    missing = sorted((required | jobs) - ready)
    if missing:
        errors = {k: troops.skipped.get(k) for k in missing}
        raise ValueError(f"Unresolved group types: {errors}")
    materials = _materials(batches).values()
    tmp = None
    try:
        with NamedTemporaryFile(dir=directory, delete=False) as raw:
            tmp = Path(raw.name)
            with gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=1, mtime=0) as packed:
                with io.BufferedWriter(packed, 256 << 10) as out:
                    groups = _write_scene(out, entry, images, batches, world, hero, troops, movies,
                                          rigs, first_troop)
                    expanded = out.tell()
                    if expanded > _MAX_BYTES:
                        raise ValueError("Expanded scene exceeds 512 MiB")
        with tmp.open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        publish(tmp, destination)
    finally:
        if tmp is not None:
            tmp.unlink(missing_ok=True)
    return dict(scene=key, campaign=entry.campaign, bonus=entry.bonus, sha256=digest,
                format=_FORMAT,
                props=_props_report(world.props),
                placed_material_batches=sum(b.kind != prepare.ACTOR for b in batches if b.material),
                actor_material_batches=sum(b.kind == prepare.ACTOR for b in batches if b.material),
                cloth_parts=len(troops.cloth_parts),
                reflective_batches=sum(m.style in REFLECTIVE for m in materials),
                moving_lava_batches=sum(m.style == 7 for m in materials),
                translucent_batches=sum(m.translucent for m in materials),
                specular_batches=sum(m.specular_power > 0 for m in materials),
                bytes=destination.stat().st_size, expanded=expanded, source_sha256=sources, player=hero.type,
                weapons=len(hero.weapons), pieces=len(hero.pieces), groups=groups,
                light=dict(direct=world.direct, specular=world.specular, ambient=world.ambient, fog=world.fog),
                skin_choices=sum(len(names) for pieces in troops.skins.values() for names in pieces),
                breakable=sorted(troops.bones),
                projectiles=[kind for kind, *_ in troops.types if kind in army.SHOT_KINDS],
                ryvius=any(t[0] == army.RYVIUS for t in troops.types),
                alternate_sky=key == "YW_IN",
                required=sorted(required), second_jobs=sorted(jobs), types=[t[0] for t in troops.types],
                skipped=troops.skipped, warnings=troops.warnings, omitted=world.omitted,
                effects=[e.effect for e in world.motion], palette=sum(r.size * r.phases for r in rigs),
                images=len(images), batches=len(batches), troop_batches=len(troops.bindings),
                movies=movies.scenes, absent_movies=movies.absent,
                simplified_models=movies.simplified,
                movie_models=[dict(skin=m.skin, model=m.model, flags=m.flags, joints=len(m.joints),
                                   anchor=m.anchor, batches=m.batches)
                              for m in movies.models],
                water=sum(b.kind == environment.WATER for b in batches),
                grass=len(world.ground.grass) // 48,
                triangles=sum(len(b.indices) // 12 * (len(b.instances) // 64)
                              for b in batches[:first_troop]))


def _one(args):
    data, folder, entry = args
    try:
        return prepare_mission(data, folder, entry)
    except (ValueError, KeyError, IndexError, OSError, ArithmeticError, struct.error) as e:
        return {"scene": entry.name, "error": f"{type(e).__name__}: {e}"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("data", type=Path, help="The installed game's data directory")
    parser.add_argument("out", type=Path, help="New private directory outside source control")
    parser.add_argument("--map", action="append", type=catalog.map_name, dest="maps",
                        help="Restrict to named campaign mission(s), e.g. VF_IN")
    parser.add_argument("--jobs", type=int, choices=range(1, 9), default=1)
    args = parser.parse_args()
    entries = catalog.missions(args.data)
    if args.maps:
        missing = set(args.maps) - {e.name for e in entries}
        if missing:
            parser.error(f"Unknown campaign maps: {sorted(missing)}")
        entries = [e for e in entries if e.name in args.maps]
    args.out.mkdir(parents=True, mode=0o700, exist_ok=False)
    manifest = {"format": _FORMAT, "missions": [],
                "particles": particles.prepare_particles(args.data, args.out / "particles.n3fx")}
    if any(e.campaign == 0 for e in entries):
        manifest["trail"] = trail.prepare(args.data, args.out / "inphyy.n3trail")
    inputs = [(args.data, args.out, entry) for entry in entries]

    def report(results):
        for result in results:
            manifest["missions"].append(result)
            print(result["scene"], result.get("error", "prepared"), flush=True)

    if args.jobs == 1:
        report(map(_one, inputs))
    else:
        with ProcessPoolExecutor(max_workers=args.jobs) as pool:
            report(pool.map(_one, inputs))
    players = {row["player"] for row in manifest["missions"] if "player" in row}
    manifest["trails"] = {
        str(kind): trail.prepare_player(args.data, args.out / f"{kind}.n3trail", kind)
        for kind in sorted(players) if trail.has_profile(kind)
    }
    with (args.out / "manifest.json").open("x", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
    if any("error" in item for item in manifest["missions"]):
        raise SystemExit("Incomplete campaign. See the private manifest.")


if __name__ == "__main__":
    main()

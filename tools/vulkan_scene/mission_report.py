"""Relate the private producer and present traces of integrated missions.

All times are monotonic. Present timestamps are returns from the SDK, not
display feedback. Report every logged interval, including a repeated image or
a switch to the original path, and never infer TV refresh from host data.
"""
from __future__ import annotations

import argparse
from collections import Counter
import csv
import hashlib
import json
from pathlib import Path

from .report import distribution

# SampleResult in battle.h, for traces that count paints.
_REASONS = ("ok", "no world", "stalled", "no camera", "shot", "retry", "failed", "loading", "format")


def _map(row):
    key = int(row.get("map", 0))
    if not key:
        return "VF_IN"
    label = key.to_bytes(8, "little").rstrip(b"\x00").decode("ascii")
    if not all(c == "_" or "A" <= c <= "Z" or "0" <= c <= "9" for c in label):
        raise ValueError("Invalid map key")
    return label


def summarize(directory: Path) -> dict:
    hashes = {}

    def load(name):
        path = directory / name
        hashes[name] = hashlib.sha256(path.read_bytes()).hexdigest()
        with path.open(encoding="ascii", newline="") as f:
            rows = list(csv.DictReader(f))
        if any(None in row or None in row.values() for row in rows):
            raise ValueError(f"Partial record in {name}")
        return rows

    updates, frames, skips = load("updates.csv"), load("frames.csv"), load("skips.csv")
    sources = {}
    previous = None
    for u in updates:
        t = int(u["start_ns"])
        if t > int(u["finish_ns"]) or t in sources:
            raise ValueError("Bad producer clock")
        if int(u["status"]) == 0:
            if "sword_published" in u:
                seen, added, rejected, published, mask, deferred = (
                    int(u["sword_" + k]) for k in
                    ("seen", "appended", "rejected", "published", "material_mask", "deferred"))
                if (not 0 <= deferred <= published <= added <= seen or published > 4
                        or seen != published + rejected or not 0 <= mask < 16
                        or bool(mask) != bool(published) or mask.bit_count() > published):
                    raise ValueError("Invalid native trail receipts")
            # An update without a world does not end the visit. The serials and
            # the visit tell below whether two worlds may form a pair.
            sources[t] = (u, previous)
            previous = u

    def stamps(rows, col):
        return distribution([int(r[col]) for r in rows])

    def bounds(rows, col):
        values = [int(r[col]) for r in rows]
        return [min(values), max(values)] if values else []

    def clock_cost(rows, start, end):
        # Convert individual durations to successive intervals for the same
        # percentile definition as the other reports.
        ts = [0]
        for r in rows:
            delta = int(r[end]) - int(r[start])
            if delta < 0:
                raise ValueError("Invalid measured duration")
            if delta:
                ts.append(ts[-1] + delta)
        return distribution(ts).get("ms")

    # Each row carries the GPU time of the picture recorded gpu_age rows before.
    gpu_times = {}
    for i, row in enumerate(frames):
        age = int(row.get("gpu_age", 0))
        if 0 < age <= i:
            focus = "focus" if frames[i - age]["focus"] == "1" else "plain"
            for part in ("scene", "output"):
                gpu_times.setdefault(f"{part}_{focus}", []).append({"start": 0, "end": row[f"gpu_{part}_ns"]})

    joined = []
    projectile_frames = water_bomb_frames = ryvius_frames = throw_frames = 0
    unique = set()
    visits = set()
    growth = {}
    effect_banks = {}
    mesh_banks = {}
    history_banks = {}
    capacity_banks = {}
    last_source = None
    readable_source = None
    actions = {}
    for row in frames:
        source = int(row["source_ns"])
        if source not in sources:
            raise ValueError("Display state missing from the producer trace")
        step, prior = sources[source]
        fraction = int(row["fraction_ns"])
        discrete = int(row.get("discrete", "0"))
        if (step["serial"] != row["serial"] or discrete not in (0, 1)
                or (discrete and fraction != 25_000_000)):
            raise ValueError("Incorrect source for rendered pose")
        if not discrete and (not prior or (int(prior["serial"])+1) % (2**32) != int(step["serial"])):
            raise ValueError("Pose pair spans a cut")
        for field in ("map", "protagonist", "visit"):
            if (row.get(field) != step.get(field) or
                    (not discrete and prior.get(field) != step.get(field))):
                raise ValueError("Pose belongs to a different mission or player")
        if not (int(step["finish_ns"]) <= int(row["sample_ns"]) <= int(row["recorded_ns"])
                <= int(row["present_ns"])):
            raise ValueError("Invalid ordering across U and the Vulkan presenter")
        if not 0 <= fraction <= 25_000_000:
            raise ValueError("Pose outside the source step")
        # The end pose owns the new roster only at the exact endpoint.
        selected = step if fraction == 25_000_000 else prior
        # The army and the camera go on without the player.
        player = row.get("player", "1") == "1"
        if player and selected.get("presence") == "0":
            raise ValueError("Player drawn from a bank without one")
        if not player and (int(row["player_changed"]) or int(row["strips"])):
            raise ValueError("Actor pose or trail outlived the player")
        # Use the same discrete endpoint as equipment. One action step can
        # contribute to several pictures. Count its INFO category only once.
        if selected.get("clip_valid") == "1":
            if not 0 <= int(selected["clip"]) < 4096 or not 0 <= float(selected["cursor"]) < 65536:
                raise ValueError("Invalid campaign animation marker")
            actions[selected["start_ns"]] = int(selected["clip_category"])
        if "roster_ns" in row:
            visit = row["visit"]
            if int(visit) <= 0 or row["roster_ns"] != selected["start_ns"]:
                raise ValueError("Wrong roster epoch or source time")
            changed = [int(row[k]) for k in ("arrivals", "departures", "joined", "left")]
            if min(changed) < 0 or changed[0] > int(row["formations"]):
                raise ValueError("Invalid changes in active squad count")
            if (bool(changed[0]) != bool(int(row["first_group"])) or
                    (visit not in visits and any(changed))):
                raise ValueError("Inconsistent first reinforcement")
            visits.add(visit)
            # Separate an increase of the live roster from units entering
            # the frustum. Keep the exact tick for correlation with scripts.
            roster_stamp = int(row["roster_ns"])
            before = sources[roster_stamp][1]
            if (before and before.get("visit") == visit and before.get("map") == selected.get("map")
                    and (int(before["serial"]) + 1) % (2**32) == int(selected["serial"])
                    and int(selected["actors"]) > int(before["actors"]) and roster_stamp not in growth):
                growth[roster_stamp] = dict(
                    map=_map(row), visit=int(visit), serial=int(selected["serial"]),
                    actors_before=int(before["actors"]), actors=int(selected["actors"]),
                    arrivals=changed[0], first_group=int(row["first_group"]), joined=changed[2])
        if "garments" in row:
            slots, poses, hidden = (int(selected[key]) for key in
                                    ("garment_slots", "garment_poses", "garment_hidden"))
            # A piece without a usable palette follows the body instead.
            if (min(slots, poses, hidden) < 0 or poses + hidden > min(16, slots)
                    or int(selected.get("roster_held", 0)) == 0 and int(row["garments"]) > poses):
                raise ValueError("Cloth pose does not match the visible roster")
        if "fx_quads" in row:
            if "fx_ns" in row:
                tag = int(row["fx_ns"])
                if tag:
                    effect = sources.get(tag)
                    if (not effect or tag > source or not 0 <= int(row["fx_phase_ns"]) <= 25_000_000
                            or row["fx_serial"] != effect[0]["serial"]
                            or any(effect[0][k] != row[k] for k in ("visit", "map", "protagonist"))):
                        raise ValueError("Stale particle source across a visit or bank change")
                    if int(row["fx_state"]) == 11:
                        # D can finish the bank between two presentations.
                        # Each completed bank must be internally consistent.
                        cpu = tuple(int(row.get(k, 0)) for k in (
                            "fx_cpu_attempts", "fx_cpu_commits", "fx_cpu_elements"))
                        if not (0 <= cpu[1] <= cpu[0] and
                                cpu[1] <= int(row["fx_emitted"]) and
                                0 <= cpu[2] <= int(row["fx_accepted"]) and
                                (not cpu[2] or cpu[1])):
                            raise ValueError("Impossible CPU particle submission")
                        signature = tuple(int(row[k]) for k in (
                            "fx_emitted", "fx_accepted", "fx_dropped", "fx_reject")) + cpu
                        if "blend_unknown" in row:
                            counts = tuple(int(row[f"blend_{stage}_{mode}"])
                                           for stage in ("seen", "used")
                                           for mode in ("211", "241", "205", "245", "441"))
                            if min(counts) < 0 or any(a < b for a, b in zip(counts[:5], counts[5:])):
                                raise ValueError("Invalid particle blend accounting")
                            signature += counts + (int(row["blend_unknown"]), int(row["blend_mismatch"]))
                        if "mesh_count" in row:
                            signature += tuple(int(row[k]) for k in (
                                "mesh_count", "mesh_runs", "mesh_reasons", "mesh_candidates",
                                "mesh_submitted", "mesh_rejected", "mesh_skipped"))
                        if "history_quads" in row:
                            history = tuple(int(row[k]) for k in (
                                "history_requested", "history_committed", "history_quads",
                                "history_world_candidates", "history_world_submitted"))
                            if (min(history) < 0 or history[1] > history[2]
                                    or history[2] > int(row["fx_accepted"]) or history[4] > history[3]
                                    or (history[1] and not history[0])):
                                raise ValueError("Invalid history material submission")
                            history_banks[tag] = history
                            signature += history
                        if "fx_peak_range" in row:
                            capacities = tuple(int(row[k]) for k in (
                                "fx_quad_limit", "fx_material_limit", "fx_fade_limit", "fx_peak_range"))
                            capacity_banks[tag] = capacities
                            signature += capacities
                        if effect_banks.setdefault(tag, signature) != signature:
                            raise ValueError("Completed particle bank changed after publication")
                elif int(row["fx_state"]):
                    raise ValueError("Particle batch with no draw token")
            count = int(row["fx_quads"])
            runs, mask = int(row["fx_runs"]), int(row["fx_mask"])
            limit = 16384 if "fx_peak_range" in row else 1024
            if "fx_peak_range" in row:
                over = sum(int(row[k]) for k in ("fx_quad_limit", "fx_material_limit", "fx_fade_limit"))
                if not (0 <= int(row["fx_peak_range"]) <= 16384 and
                        0 <= over <= int(row["fx_dropped"]) and over == int(row["fx_overflows"])):
                    raise ValueError("Inconsistent particle capacity diagnostics")
            if not (0 <= runs <= count <= int(row["fx_accepted"]) <= limit and
                    0 <= mask < 1 << 32 and mask.bit_count() <= runs and
                    0 <= int(row.get("fx_volumes", 0)) <= count and
                    bool(count) == bool(runs) == bool(mask)):
                raise ValueError("Inconsistent particle draw ranges")
            if count and int(row["fx_state"]) != 11:  # 1 + EmitterStatus::complete
                raise ValueError("Particles emitted from an incomplete bank")
            if "mesh_count" in row:
                instances, ranges = int(row["mesh_count"]), int(row["mesh_runs"])
                # The rigid list can be complete even when the later particle
                # pass is missing. A bank change (8) invalidates both lists.
                if (not 0 <= ranges <= instances <= 64 or bool(ranges) != bool(instances)
                        or instances > min(int(row["mesh_candidates"]), int(row["mesh_submitted"]))
                        or instances and (int(row["fx_state"]) not in (3, 4, 5, 6, 7, 9, 10, 11)
                                          or not int(row["fx_ns"]))):
                    raise ValueError("Invalid rigid effect submission")
                # The rigid list can succeed without the billboard pass. Count
                # one published list per source, independent of blend columns.
                if instances and mesh_banks.setdefault(int(row["fx_ns"]), instances) != instances:
                    raise ValueError("Rigid effect count changed within one bank")
            if "history_copied" in row:
                copied, drawn, skipped = (int(row[k]) for k in (
                    "history_copied", "history_drawn", "history_skipped"))
                current = (row["visit"], int(row["fx_ns"]), int(row["fx_serial"]))
                if (copied not in (0, 1) or min(drawn, skipped) < 0 or (drawn and skipped)
                        or drawn + skipped > min(count, int(row["history_quads"]))):
                    raise ValueError("Invalid history draw counters")
                if copied:
                    if (not drawn or not last_source or last_source[0] != current[0]
                            or not 0 < last_source[1] < current[1]
                            or (last_source[2] + 1) % (2**32) != current[2]):
                        raise ValueError("History copied across a cut or repeated source")
                    readable_source = current
                elif current != last_source:
                    readable_source = None
                if drawn and current != readable_source:
                    raise ValueError("History sampled without a previous resolve")
                last_source = current
        if int(row.get("map", 0)) and "shots" in selected:
            roots, shots = int(selected["roots"]), int(selected["shots"])
            ryvius = int(selected.get("ryvius", 0))
            # A held roster is a copy of an earlier bank, outside these counts.
            drawn = int(row["actors"]) + int(row.get("actors_omitted", 0))
            if min(roots, shots, ryvius) < 0 or (
                    not int(selected.get("roster_held", 0)) and drawn != roots + shots + ryvius):
                raise ValueError("Rendered population does not match live bodies and effects")
            ryvius_frames += ryvius > 0
            if not 0 <= int(selected["matched"]) <= int(selected["alternatives"]) <= roots:
                raise ValueError("Invalid count of resolved body materials")
            bombs = int(selected.get("water_bombs", 0))
            if not 0 <= bombs <= shots:
                raise ValueError("Invalid WaterBomb population")
            throws = int(selected.get("throws", 0))
            if not 0 <= throws <= shots - bombs or (throws and int(selected["protagonist"]) != 1004):
                raise ValueError("Invalid thrown object population")
            removed = int(selected.get("removed", 0))
            gaps = int(selected.get("pickup_gaps", 0))
            limit = {"VG_VI": 73, "PH_VI": 60}.get(_map(row), 0)
            if min(removed, gaps) < 0 or removed + gaps > limit:
                raise ValueError("Invalid ground object count")
            throw_frames += throws > 0
            projectile_frames += shots > 0
            water_bomb_frames += bombs > 0
        if row.get("alternate_sky", "0") != "0" and (
                row["alternate_sky"] != "1" or _map(row) != "YW_IN"):
            raise ValueError("Invalid scripted sky outside YW_IN")
        if "weapon" in row:
            weapon = int(row["weapon"])
            other = int(row.get("protagonist", 0)) not in (0, 1002)
            if weapon not in range(33 if other else 9) or row["weapon"] != (selected["weapon"] if player else "0"):
                raise ValueError("Displayed weapon does not match its pose")
            if other and weapon and not int(selected["equipment_mask"]) & (1 << (weapon - 1)):
                raise ValueError("Primary weapon is missing from the visible equipment")
        capacity = {1005: 1200, 1006: 600}.get(int(row.get("protagonist", 0)), 300)
        if not 0 <= int(row.get("strips", "0")) <= capacity or (discrete and int(row.get("strips", 0))):
            raise ValueError("Invalid trail geometry at a cut")
        joined.append(step)
        # The end of (N-1, N) is the start of (N, N+1), not a new time.
        instant = (int(row["serial"]) * 25_000_000 + fraction) % (2**32 * 25_000_000)
        unique.add((_map(row), row.get("visit"), instant))

    # The scene covers a visit whole. A held paint repeats its last image, and
    # any other one showed the original output: that is what must not happen.
    held, uncomposed = Counter(), Counter()
    longest_hold = 0
    for r in skips:
        cause = _REASONS[int(r["reason"])] if "paints" in r else r["reason"]
        kept = r.get("held") == "1"
        (held if kept else uncomposed)[cause] += int(r.get("paints", 1))
        if kept:
            longest_hold = max(longest_hold, int(r["last_ns"]) - int(r["sample_ns"]))

    return dict(
        sha256=hashes,
        update_count=len(updates), accepted_updates=len(sources),
        update_status=dict(Counter(u["status"] for u in updates)),
        updates=stamps(updates, "start_ns"),
        read_ms=clock_cost([u for u in updates if u["status"] == "0"], "start_ns", "finish_ns"),
        observed={key: bounds(updates, key) for key in (
            "groups", "squads", "foreign", "ambiguous", "rejected", "actors", "identified",
            "outside", "roots", "dead", "swords", "enemies", "archers", "leader",
            "posed_swords", "posed_enemies", "posed_archers", "posed_leader",
            "scripted", "alternatives", "matched", "wrecks", "shots", "shot_gaps",
            "water_bombs", "ryvius", "ryvius_gaps", "throws", "removed", "pickup_gaps",
            "light_bank", "lights", "highlights", "distant_parts", "attachment_bank",
            "garment_slots", "garment_poses", "garment_hidden", "garment_unposed",
            "sword_seen", "sword_appended", "sword_rejected", "sword_published", "sword_deferred",
            "attachment_writes", "attachment_rejects", "held_roots",
            "link_fx_adds", "link_fx_removes", "link_block", "link_seen", "link_fault", "link_pending",
            "second_jobs", "job_poses", "job_types", "job_bodies", "job_weapons", "fault_job",
            "cinema_actors", "cinema_parts", "props_broken", "props_fading", "props_moving", "prop_poses",
            "ground_rings", "ground_targets", "target_arrow", "line_trails", "line_points", "sprites",
            "light_shafts", "lens_flare", "stone_fields", "spark_clouds", "blade_trails", "blade_faults", "liquids")
            if not updates or key in updates[0]},
        clip_steps=len(actions), clip_categories=dict(Counter(actions.values())),
        attack_steps=sum(12 <= category <= 15 for category in actions.values()),
        frame_count=len(frames), source_steps=len({u["start_ns"] for u in joined}),
        missions=dict(Counter(_map(r) for r in frames)),
        protagonists=dict(Counter(r["protagonist"] for r in frames if "protagonist" in r)),
        placements=bounds(frames, "placements") if frames and "placements" in frames[0] else [],
        discrete_frames=sum(int(r.get("discrete", "0")) for r in frames),
        frames_without_player=sum(r.get("player", "1") == "0" for r in frames),
        camera_sources=dict(Counter(u["camera_source"] for u in updates
                                    if "camera_source" in u and u["status"] in ("0", "4"))),
        degraded={key: sum(int(u[key]) > 0 for u in updates) for key in
                  ("player_held", "equipment_held", "camera_held", "units_omitted", "units_held",
                   "units_rest", "roster_held", "screen_omitted", "cinema_held",
                   "cinema_omitted", "cinema_unknown", "cinema_unposed", "cinema_joints", "props_held",
                   "ground_faults", "line_dropped", "line_faults", "extra_faults") if updates and key in updates[0]},
        # Effect classes 0 to 34 drawn by the game that no reader knows, by updates.
        effect_classes_unknown=dict(sorted(Counter(
            i for u in updates for i in range(64)
            if int(u.get("effect_classes_unknown", 0)) >> i & 1).items())),
        # SKIN names that the catalogue of cutscene models still lacks.
        cinema_missing=dict(Counter(u["cinema_missing"] for u in updates if u.get("cinema_missing"))),
        live_scenery={key: bounds(frames, key) for key in
                      ("props_drawn", "props_moving", "props_fading", "props_omitted", "props_veiled")
                      if frames and key in frames[0]},
        cinema_frames=sum(int(r.get("cinema_drawn", 0)) > 0 for r in frames),
        cinema={key: bounds(frames, key) for key in
                ("cinema_drawn", "cinema_moving", "cinema_fading", "cinema_omitted")
                if frames and key in frames[0]},
        elements={key: bounds(frames, key) for key in
                  ("light_marks_drawn", "rings_drawn", "target_arrow_drawn", "ribbons_drawn", "sprites_drawn",
                   "shafts_drawn", "stones_drawn", "flare_drawn", "elements_dropped", "blades_drawn", "sparks_drawn", "liquids_drawn")
                  if frames and key in frames[0]},
        elements_lost=dict(Counter(cause for r in frames
                                   for cause in (r.get("elements_lost") or "").split("|") if cause)),
        frames_with_omitted_props=sum(int(r.get("props_omitted", 0)) > 0 for r in frames),
        frames_with_omitted_cinema=sum(int(r.get("cinema_omitted", 0)) > 0 for r in frames),
        omitted_actors=sum(int(r.get("actors_omitted", 0)) for r in frames),
        screen_effect_frames=sum(int(r.get("screen_effects", 0)) > 0 for r in frames),
        gpu_ms={key: clock_cost(rows, "start", "end") for key, rows in sorted(gpu_times.items())},
        focus_frames=sum(int(r.get("focus", 0)) > 0 for r in frames),
        frames_without_screen_passes=sum(int(r.get("screen_passes", 2)) < 2 for r in frames),
        weapons=dict(Counter(r["weapon"] for r in frames if "weapon" in r)),
        visits=len(visits), roster_growth=list(growth.values()),
        arrivals=sum(int(r.get("arrivals", 0)) for r in frames),
        departures=sum(int(r.get("departures", 0)) for r in frames),
        joined=sum(int(r.get("joined", 0)) for r in frames),
        left=sum(int(r.get("left", 0)) for r in frames),
        cloth_frames=sum(int(r.get("garments", 0)) > 0 for r in frames),
        mesh_frames=sum(int(r.get("mesh_count", 0)) > 0 for r in frames),
        mesh_instances=sum(mesh_banks.values()),
        history_requests=sum(b[0] for b in history_banks.values()),
        history_commits=sum(b[1] for b in history_banks.values()),
        history_quads=sum(b[2] for b in history_banks.values()),
        history_producers=sum(b[4] for b in history_banks.values()),
        history_copies=sum(int(r.get("history_copied", 0)) for r in frames),
        history_draws=sum(int(r.get("history_drawn", 0)) for r in frames),
        history_skips=sum(int(r.get("history_skipped", 0)) for r in frames),
        particle_frames=sum(int(r.get("fx_quads", 0)) > 0 for r in frames),
        peak_particles=max((int(r.get("fx_quads", 0)) for r in frames), default=0),
        particle_volume_frames=sum(int(r.get("fx_volumes", 0)) > 0 for r in frames),
        particle_banks=len(effect_banks),
        particle_peak_range=max((r[3] for r in capacity_banks.values()), default=0),
        particle_capacity_drops={k: sum(r[i] for r in capacity_banks.values())
                                 for i, k in enumerate(("quad", "material", "fade"))},
        particle_banks_with_draws=sum(r[1] > 0 for r in effect_banks.values()),
        particle_dropped_ranges=sum(r[2] for r in effect_banks.values()),
        particle_cpu_attempts=sum(r[4] for r in effect_banks.values()),
        particle_cpu_commits=sum(r[5] for r in effect_banks.values()),
        particle_cpu_elements=sum(r[6] for r in effect_banks.values()),
        particle_states=dict(Counter(r["fx_state"] for r in frames if "fx_state" in r)),
        projectile_frames=projectile_frames,
        water_bomb_frames=water_bomb_frames,
        throw_frames=throw_frames,
        ryvius_frames=ryvius_frames,
        alternate_sky_frames=sum(int(r.get("alternate_sky", "0")) for r in frames),
        trail_frames=sum(int(r.get("strips", "0")) + int(r.get("blades_drawn", "0")) > 0 for r in frames),
        peak_strips=max((int(r.get("strips", "0")) for r in frames), default=0),
        unique_instants=len(unique), present_results=dict(Counter(r["result"] for r in frames)),
        sizes=dict(Counter(f'{r["width"]}x{r["height"]}' for r in frames)),
        # Older traces include only the final presentation rectangle.
        render_sizes=dict(Counter(f'{r["draw_width"]}x{r["draw_height"]}'
                                  for r in frames if "draw_width" in r and "draw_height" in r)),
        sample=stamps(frames, "sample_ns"), present_return=stamps(frames, "present_ns"),
        uncomposed_paints=sum(uncomposed.values()), uncomposed_by_reason=dict(uncomposed),
        held_paints=sum(held.values()), held_by_reason=dict(held), longest_hold_ms=longest_hold / 1e6,
        hud_status=dict(Counter(r["hud_status"] for r in frames)),
        frames_without_hud=sum((r["hud_status"], r["hud"]) not in (("1", "1"), ("2", "0")) for r in frames),
        hud_swaps=len({r["hud_swap"] for r in frames}),
        hud_rejections=dict(Counter(r["hud_vetoes"] for r in frames + skips if int(r["hud_vetoes"]))),
        recording_ms=clock_cost(frames, "sample_ns", "recorded_ns"),
        visible_layers={key: bounds(frames, key) for key in ("actors", "posed", "moving")},
        changes={key: sum(int(r[key]) for r in frames) for key in
                 ("late", "camera_changed", "player_changed", "hud")},
        physical_display_verified=False)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    print(json.dumps(summarize(parser.parse_args().directory), indent=2))

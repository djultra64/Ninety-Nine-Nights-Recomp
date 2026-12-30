"""Audit an existing Vulkan scene measurement; never starts the game."""

from __future__ import annotations

import argparse
from collections import Counter
import csv
import hashlib
import json
from pathlib import Path


def distribution(stamps_ns: list[int]) -> dict:
    times = sorted((b-a) / 1e6 for a, b in zip(stamps_ns, stamps_ns[1:]))
    if not times:
        return {"intervals": 0}
    if times[0] <= 0:
        raise ValueError("Duplicate or reversed timestamps")

    def percentile(p):
        pos = p * (len(times)-1)
        left = int(pos)
        return times[left] + (times[min(left+1, len(times)-1)] - times[left])*(pos-left)

    return dict(intervals=len(times), fps=len(times)*1e9/(stamps_ns[-1]-stamps_ns[0]),
                ms={**{f"p{p:g}": percentile(p/100) for p in (50, 95, 99, 99.9)}, "max": times[-1]},
                over_ms={f"{ms:.3f}": sum(t > ms for t in times)
                         for ms in (1000/120, 1000/60, 1000/30, 50, 100, 250, 1000, 2900)})


def report(directory: Path) -> dict:
    metadata = json.loads((directory / "timings.json").read_text())
    count = metadata["frames"]
    hashes = {}

    def read(name):
        file = directory / name
        hashes[name] = hashlib.sha256(file.read_bytes()).hexdigest()
        with file.open(newline="") as f:
            rows = list(csv.DictReader(f))
        if len(rows) != count or any(int(row["frame"]) != i for i, row in enumerate(rows)):
            raise ValueError(f"Unexpected or missing frame index in {name}")
        return rows

    frames = read("frames.csv")
    host = distribution([round(float(r["return_ms"])*1e6) for r in frames])
    if abs(host["fps"]-metadata["return_fps"]) > .01:
        raise ValueError("Host timestamps and reported frame rate disagree")
    summary = dict(frames=count, device=metadata["device"], mode=metadata["mode"],
                   gameplay=metadata["gameplay"], resolution=metadata["resolution"],
                   requested_hz=metadata.get("requested_hz"), visual_samples=len({r["visual_s"] for r in frames}),
                   motion_samples=metadata.get("motion_samples"), motion_seconds=metadata.get("motion_seconds"),
                   motion_excluded=metadata.get("motion_excluded"),
                   player_pose_changes=metadata.get("player_pose_changes"),
                   pixel_changes=metadata.get("pixel_changes"), host=host,
                   compositor=None, sha256=hashes)
    if metadata.get("live"):
        sample = [int(r["sample_ns"]) for r in frames]
        latest = [int(r["latest_ns"]) for r in frames]
        serial = [int(r["serial"]) for r in frames]
        if (any(t < source for t, source in zip(sample, latest)) or
                any(b < a for a, b in zip(latest, latest[1:])) or
                any((b-a) % 2**32 > 4 for a, b in zip(serial, serial[1:]))):
            raise ValueError("Invalid live source sequence or clock")
        summary["live"] = dict(source_steps=len(set(serial)), late_poses=metadata["late_poses"],
                               camera_changes=metadata["camera_changes"],
                               max_latest_age_ms=max(t-s for t, s in zip(sample, latest))/1e6,
                               sampling=distribution(sample))
    if (directory / "presentation.csv").is_file():
        rows = read("presentation.csv")
        shown = [row for row in rows if row["status"] == "presented"]
        stamps = [int(row["present_ns"]) for row in shown]
        counts = dict(Counter(row["status"] for row in rows))
        summary["compositor"] = dict(status=counts, distinct_stamps=len(set(stamps)),
                                     flags=dict(Counter(r["flags"] for r in shown)),
                                     refresh_ns=dict(Counter(r["refresh_ns"] for r in shown)))
        # A compositor can attach several requests to one surface commit.
        # Count unique instants and expose duplicates instead of treating a
        # callback (or a submitted frame) as proof of a distinct presentation.
        distinct = list(dict.fromkeys(stamps))
        summary["compositor"].update(distribution(distinct))
        display = metadata.get("display_hz", 0)
        if display > 0:
            summary["compositor"]["gaps_over_1_5_periods"] = sum(
                b-a > 1.5e9/display for a, b in zip(distinct, distinct[1:]))
    return summary


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    print(json.dumps(report(parser.parse_args().directory), indent=2))

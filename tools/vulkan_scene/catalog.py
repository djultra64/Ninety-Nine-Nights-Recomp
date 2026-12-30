"""Every map that the game can load: the missions of the player's briefing tables,
in traversal order, and the five that the program names by itself."""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import re
import struct


# Maps outside of the briefing tables, with the index of the campaign whose hero
# they show. Event 40 follows the last mission of a campaign and, in four of the
# seven, loads an epilogue (stages 17 to 20). Its script only plays the real-time
# movie of the same name, which lies in the folder of that hero. Event 20 is the
# tutorial of the title screen (stage 16), played with Inphyy.
_DIRECT = {"CEM": 2, "CED01": 5, "PFVED": 6, "AWED": 0, "DM_MP": 0}


@dataclass(frozen=True, slots=True)
class Mission:
    name: str
    campaign: int
    bonus: bool


def map_name(name: str) -> str:
    """An exact BSMAP stem. No directories, partial matches or arbitrary suffixes."""
    if not name.isascii():
        raise ValueError("Invalid mission name")
    key = name.upper().removesuffix(".BSMAP")
    if not re.fullmatch("[A-Z0-9_]{1,8}", key):
        raise ValueError("Invalid mission name")
    return key


def briefing_maps(data: bytes) -> list[str]:
    """Text fields in TXT[B] have tag 4 and a length including the trailing NUL."""
    names = []
    for match in re.finditer(rb"[\x20-\x7e]+\.bsmap\x00", data, re.IGNORECASE):
        # The low byte of a long string's size can itself be printable. Only a
        # complete type-4 field can supply a map and therefore a file name.
        start, end = match.span()
        if start < 8 or struct.unpack_from(">II", data, start - 8) != (4, end - start):
            raise ValueError("Invalid BSMAP reference in briefing")
        names.append(map_name(data[start:end-1].decode("ascii")))
    if not names:
        raise ValueError("No missions in briefing")
    return names


def missions(data: Path) -> list[Mission]:
    """Preserve briefing order. The extended opening table repeats the main route.

    The maps without a briefing come last.
    """
    folder = data / "Briefing"
    order: dict[str, Mission] = {}
    for bonus in (False, True):
        for campaign in range(7):
            path = folder / f"briefing_{campaign}{'_bonus' if bonus else ''}.txtb"
            if bonus and not path.exists():
                continue
            for name in briefing_maps(path.read_bytes()):
                entry = order.setdefault(name, Mission(name, campaign, bonus))
                if entry.campaign != campaign:
                    raise ValueError(f"Ambiguous campaign for {name}")
    for name, campaign in _DIRECT.items():
        if name in order:
            raise ValueError(f"{name} has a briefing")
        order[name] = Mission(name, campaign, False)
    return list(order.values())

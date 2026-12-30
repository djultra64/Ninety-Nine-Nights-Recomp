"""Installed tables that say which unit types a mission has and what they wear.

CHARDATA.SOX holds one row per unit type, counted from zero. partstable.txt
lists the meshes each type carries. The BSMAP actor groups name the types that
the mission places.
"""

from __future__ import annotations

from dataclasses import dataclass
import struct

from .assets import sections


# A SOX table reserves 128 column records of a 64 byte name and a type.
_COLUMN = struct.Struct(">64sI")
_COLUMNS = 128
_FIRST_ROW = 12 + _COLUMN.size * _COLUMNS
_NUMBERS = {2: struct.Struct(">i"), 3: struct.Struct(">i"), 4: struct.Struct(">f")}
_TEXT = 1
_REQUIRED = {"name": _TEXT, "skin name": _TEXT, "skin variation num": 3,
             "ani name": _TEXT, "unit type": 3, "Parts file": _TEXT, "Second Job Index": 3}
_GROUP = struct.Struct(">94i")
_PLAYER_CLASSES = (0, 1)


def chardata(blob: bytes) -> list[dict]:
    """Rows of CHARDATA.SOX. The position in the list is the unit kind."""
    if len(blob) < _FIRST_ROW:
        raise ValueError("Truncated unit table")
    _, columns, rows = struct.unpack_from(">3I", blob)
    if not 0 < columns <= _COLUMNS or not 0 < rows <= 4096:
        raise ValueError("Unexpected unit table size")
    header = []
    for i in range(columns):
        raw, kind = _COLUMN.unpack_from(blob, 12 + _COLUMN.size * i)
        header.append((raw.split(b"\0")[0].decode("latin1"), kind))
    types = dict(header)
    if any(types.get(name) != kind for name, kind in _REQUIRED.items()):
        raise ValueError("Unexpected unit table columns")

    offset = _FIRST_ROW
    table = []
    for row in range(rows):
        ident, = struct.unpack_from(">I", blob, offset)
        offset += 4
        if ident != row + 1:
            raise ValueError("Unit table rows are not consecutive")
        values = {}
        for name, kind in header:
            if kind == _TEXT:
                size, = struct.unpack_from(">H", blob, offset)
                offset += 2
                raw = blob[offset:offset + size]
                if len(raw) != size:
                    raise ValueError("Truncated unit table string")
                values[name] = raw.split(b"\0")[0].decode("latin1")
                offset += size
            elif kind in _NUMBERS:
                values[name], = _NUMBERS[kind].unpack_from(blob, offset)
                offset += _NUMBERS[kind].size
            else:
                raise ValueError(f"Unknown unit table column type {kind}")
        table.append(values)
    if not blob[offset:].startswith(b"THEND") or len(blob) - offset > 80:
        raise ValueError("Unit table does not end after its last row")
    return table


def resource_name(path: str) -> str:
    """The pack directory stores the uppercase basename only."""
    return path.replace("/", "\\").rsplit("\\", 1)[-1].upper()


def available_kinds(table: list[dict], groups: set[int], players: set[int],
                    resources, characters, warnings: list[str]) -> set[int]:
    """Complete the group list with selectable guards and alternate jobs.

    Several units use an INFO whose stem differs from the unit name. An INFO
    can also be shared by different actors. Only add an extra job when the
    mission supplies its actual skeleton. The live kind still selects the rig.
    """
    by_file: dict[str, set[int]] = {}
    for kind, row in enumerate(table):
        for name in (row["name"].upper() + ".INFO", resource_name(row["Parts file"])):
            if name.endswith(".INFO"):
                by_file.setdefault(name, set()).add(kind)

    kinds = set(groups)
    for filename in sorted(resources):
        if not filename.endswith(".INFO"):
            continue
        matches = by_file.get(filename)
        if not matches:
            warnings.append(f"{filename}: no matching unit or parts record")
            continue
        kinds.update(i for i in matches if i not in players
                     and resource_name(table[i]["ani name"]) in characters)

    # A job transition can keep its character and change its skeleton even
    # if the destination is never named in a group or has no dedicated INFO.
    for source in sorted(kinds):
        if source < 0 or source >= len(table):
            continue  # The resolver reports an invalid group kind.
        target = table[source]["Second Job Index"]
        if (target >= 0 and target < len(table) and target not in players
                and resource_name(table[target]["ani name"]) in characters):
            kinds.add(target)
    return kinds


@dataclass(frozen=True)
class Entry:
    socket: str  # Bone name, or "None" for meshes that follow the body skeleton.
    kind: int  # PARTS_TYPE: 1 armour, 2 weapon, 3 projectile.
    group: int  # PARTS_GROUP.
    files: tuple[str, ...]  # Paths as written, including physics text files.


def partstable(text: str) -> dict[str, list[Entry]]:
    """UNIT_NAME blocks of partstable.txt, keyed by the upper case type name.

    Lines between blocks are ignored. A missing number reads as zero, which the
    caller rejects only for the type that uses that entry.
    """
    units: dict[str, list[Entry]] = {}
    unit = socket = None
    values: dict[str, int] = {}
    files: list[str] = []
    for raw in text.splitlines():
        line = raw.split("//")[0].strip()
        if not line:
            continue
        if line.startswith("UNIT_NAME"):
            unit = units.setdefault(line.split('"')[1].upper(), [])
            socket, values, files = None, {}, []
        elif unit is None:
            continue
        elif line == "END":
            if socket is None:
                unit = None
                continue
            unit.append(Entry(socket, values.get("PARTS_TYPE", 0), values.get("PARTS_GROUP", 0),
                              tuple(files)))
            socket, values, files = None, {}, []
        elif line.startswith('"'):
            if socket is None:
                socket = line.strip('"')
            else:
                files.append(line.strip('"'))
        else:
            key, value = line.split()[:2]
            values[key] = int(value)
    return units


def mission_kinds(level: bytes) -> tuple[set[int], set[int]]:
    """Kinds named by the actor groups: (every other group, player groups).

    Inactive groups count too. A trigger can create them later.
    """
    offsets = sections(level)
    start = offsets[8]
    version, count = struct.unpack_from(">2I", level, start)
    if version != 3 or start + 8 + _GROUP.size * count != offsets[9]:
        raise ValueError("Unsupported actor groups")
    troops: set[int] = set()
    players: set[int] = set()
    for group in range(count):
        words = _GROUP.unpack_from(level, start + 8 + _GROUP.size * group)
        if (words[0], words[7], words[45]) != (24, 148, 192):
            raise ValueError(f"Unsupported layout in actor group {group}")
        listed = words[9:14]
        if -1 in listed:
            listed = listed[:listed.index(-1)]
        found = players if words[8] in _PLAYER_CLASSES else troops
        found.update(kind for kind in (*listed, words[23]) if kind != -1)
    return troops, players

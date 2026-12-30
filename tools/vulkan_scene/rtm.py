"""Read the actors of one real-time movie, a BSRTM in the player's scene pack.

Only who appears and what they wear is kept. The game plays the timeline, and
the live reader takes the finished poses and camera from it.
"""

from __future__ import annotations

from dataclasses import dataclass

from . import models


_ACTORS, _PARTS = 1, 6  # Section numbers in the header.
_MATRIX = 48
_EQUIPPED = 3


@dataclass(frozen=True)
class Actor:
    name: str
    skin: str
    clip: str  # BA, empty for a weapon or an object.
    equipped: bool  # The game swaps this SKIN for the weapon the player carries.
    parts: tuple[str, ...]  # SKINs of the hair and cloth.


@dataclass(frozen=True)
class Scene:
    map: str  # BSMAP the scene plays in.
    actors: tuple[Actor, ...]


class _Reader(models._Reader):
    def string(self) -> str:
        """Unlike in the models, the closing NUL is optional. Object names can be Korean."""
        return bytes(self.take(self.u32())).split(b"\0")[0].decode("cp949", errors="replace")

    def close(self, end: int) -> None:
        if self.at != end:
            raise ValueError(f"BSRTM section ends at {self.at:#x}, expected {end:#x}")


def load(data: bytes) -> Scene:
    r = _Reader(data)
    if r.take(4) != b"RMF\0" or r.u32() != 102:
        raise ValueError("Unsupported BSRTM header")
    r.u32()
    offsets = [r.u32() for _ in range(r.u32())]
    if len(offsets) != 15 or offsets != sorted(offsets):
        raise ValueError("Unexpected BSRTM sections")
    r.close(offsets[0])
    r.take(8)
    level = r.string().upper()

    r.at = offsets[_ACTORS]
    found = []
    for _ in range(r.u32()):
        name, skin, clip = r.string(), r.string().upper(), r.string().upper()
        r.take(_MATRIX)
        state = r.take(r.u32())
        if len(state) != 24:
            raise ValueError(f"Unexpected state of the actor {name}")
        # Acts, lip sync and waves: some strings and one block per entry.
        for strings in (1, 3, 1):
            for _ in range(r.u32()):
                for _ in range(strings):
                    r.string()
                r.take(r.u32())
        found.append((name, skin, clip, int.from_bytes(state[16:20], "big") == _EQUIPPED))
    r.close(offsets[_ACTORS + 1])

    r.at = offsets[_PARTS]
    if r.u32() != len(found):
        raise ValueError("Actors and their parts differ")
    actors = []
    for actor in found:
        if r.u32() != 3:
            raise ValueError(f"Unsupported parts of the actor {actor[0]}")
        for _ in range(12):  # Ten sockets and two folders.
            r.string()
        parts = []
        for _ in range(8):
            r.u32()
            r.string()  # Folder.
            parts.append(r.string().upper())
        for _ in range(r.u32()):
            r.u32()
            r.string()
        actors.append(Actor(*actor, tuple(part for part in parts if part)))
    r.close(offsets[_PARTS + 1])
    return Scene(level, tuple(actors))

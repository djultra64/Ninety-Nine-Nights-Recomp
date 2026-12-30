"""Sample N3 BA v12 position and rotation tracks for the private Vulkan scene."""

from bisect import bisect_right
from dataclasses import dataclass
from math import acos, hypot, isfinite, sin
from operator import itemgetter
import re
from struct import Struct


_HEADER = Struct(">6I")
_BONE = Struct(">255s255s46f")
_U32 = Struct(">I")
_POSITION = Struct(">I3f")
_ROTATION = Struct(">I4f")
_QUATERNION = Struct(">4f")
_MATRICES = Struct(">32f")  # inverse global bind, local bind
_TIME = itemgetter(0)
# Some files keep the end of an older, longer export after the declared data.
# The longest one found is 500 KiB.
_TRAILING_LIMIT = 512 << 10
# Every position at which a bone name may start.
_NAME = re.compile(rb"(?=[A-Za-z][ -~]{1,63}\0)")


def _compose(a, b):
    """Affine product a * b for row vectors. Translation lives in row 3."""
    def row(i):
        x, y, z = a[i:i+3]
        return (x*b[0] + y*b[4] + z*b[8],
                x*b[1] + y*b[5] + z*b[9],
                x*b[2] + y*b[6] + z*b[10])

    x, y, z = row(12)
    return (*row(0), 0., *row(4), 0., *row(8), 0.,
            x+b[12], y+b[13], z+b[14], 1.)


def _local(position, rotation):
    x, y, z, w = rotation
    s = 2. / (x*x + y*y + z*z + w*w)
    return (1-s*(y*y+z*z), s*(x*y+w*z), s*(x*z-w*y), 0.,
            s*(x*y-w*z), 1-s*(x*x+z*z), s*(y*z+w*x), 0.,
            s*(x*z+w*y), s*(y*z-w*x), 1-s*(x*x+y*y), 0.,
            *position, 1.)


def _at(keys, frame, length, default):
    if not keys:
        return default
    if len(keys) == 1:
        return keys[0][1:]
    i = bisect_right(keys, frame, key=_TIME)
    a, b = keys[i-1], keys[i % len(keys)]
    # The final source frame is a real sample. Blend back to frame zero
    # over the remaining interval when the renderer requests a subframe.
    start = a[0] - (length if i == 0 else 0)
    end = b[0] + (length if i == len(keys) else 0)
    t = (frame - start) / (end - start)
    u, v = 1. - t, t
    if len(a) == 5:
        # Shortest-arc quaternion slerp. Near parallel, _local normalizes
        # the linear interpolation as part of the matrix conversion.
        dot = sum(x*y for x, y in zip(a[1:], b[1:]))
        if abs(dot) < .9995:
            angle = acos(abs(dot))
            u, v = sin(u*angle) / sin(angle), sin(v*angle) / sin(angle)
        if dot < 0:
            v = -v
    return tuple(u*x + v*y for x, y in zip(a[1:], b[1:]))


def _unit_quaternion(values):
    return all(map(isfinite, values)) and abs(hypot(*values) - 1.) <= .001


def _same_basis(a, b):
    return all(abs(a[4*row + i] - b[4*row + i]) <= .001 for row in range(3) for i in range(3))


def _bind_stretch(values):
    """(stretch, oriented): the constant matrix applied before the rotation.

    After the two bind matrices a bone stores position, rotation, stretch axis U
    and scale S, the parts of a 3ds Max affine decomposition. The local matrix
    is stretch * rotation * translation for row vectors, with
    stretch = U^-1 * S * U. Usually U does not matter and the stretch is S.
    oriented marks the other case, where the local matrix looks sheared. The
    stretch is None for a rigid bone. A local matrix that neither form
    reproduces is rejected.
    """
    local, rotation = values[16:32], values[35:39]
    axis, scale = values[39:43], values[43:46]
    if all(abs(s - 1.) <= .001 for s in scale):
        return None, False
    if min(scale) > 0:
        turn = _local((0., 0., 0.), rotation)
        diagonal = (scale[0], 0., 0., 0., 0., scale[1], 0., 0.,
                    0., 0., scale[2], 0., 0., 0., 0., 1.)
        if _same_basis(_compose(diagonal, turn), local):
            return diagonal, False
        if _unit_quaternion(axis):
            x, y, z, w = axis
            stretch = _compose(_compose(_local((0., 0., 0.), (-x, -y, -z, w)), diagonal),
                               _local((0., 0., 0.), axis))
            if _same_basis(_compose(stretch, turn), local):
                return stretch, True
    raise ValueError("BA bind scale does not match its local matrix")


def _check_trailing(tail, declared, names):
    """Accept only what looks like the leftover end of an older export.

    It must be shorter than the declared data, close like a track (the last
    rotation and an empty scale list), and hold no bone that was not declared.
    """
    size = len(tail)
    if (size > _TRAILING_LIMIT or size >= declared or size < 20 or size % 4
            or _U32.unpack_from(tail, size - 4)[0]
            or not _unit_quaternion(_QUATERNION.unpack_from(tail, size - 20))):
        raise ValueError("Unexpected trailing BA data")
    for match in _NAME.finditer(tail):
        at = match.start()
        if at + _BONE.size > size:
            break
        matrices = _MATRICES.unpack_from(tail, at + 510)
        # Both bind matrices of a bone record are affine.
        if matrices[3::4] != (0., 0., 0., 1.) * 2:
            continue
        name = bytes(tail[at:at + 255]).split(b"\0", 1)[0]
        if name.decode("ascii", errors="replace") not in names:
            raise ValueError("Trailing BA data holds an undeclared bone")


@dataclass(frozen=True)
class _Track:
    parent: int
    inverse_bind: tuple
    bind_local: tuple
    bind_rotation: tuple
    positions: tuple
    rotations: tuple
    stretch: tuple | None = None  # constant local stretch, None for a rigid bone


@dataclass(frozen=True)
class Clip:
    fps: float
    frames: int
    names: tuple[str, ...]
    _tracks: tuple[_Track, ...]
    trailing_bytes: int = 0  # unused bytes after the declared data, for reports
    oriented: tuple[str, ...] = ()  # bones stretched along rotated axes, for reports

    @property
    def bones(self):
        return len(self.names)

    def world(self, seconds: float) -> list[tuple]:
        """Joint transforms in model space, including attachment sockets."""
        frame = (seconds * self.fps) % self.frames
        result = []
        for bone in self._tracks:
            local = bone.bind_local
            if bone.positions or bone.rotations:
                t = _at(bone.positions, frame, self.frames, local[12:15])
                q = _at(bone.rotations, frame, self.frames, bone.bind_rotation)
                local = _local(t, q)
                if bone.stretch:
                    local = _compose(bone.stretch, local)
            if bone.parent >= 0:
                local = _compose(local, result[bone.parent])
            result.append(local)
        return result

    def sample(self, seconds: float) -> list[tuple]:
        """Skinning palette in BA name order, for row-vector BM vertices."""
        return self.palette(self.world(seconds))

    def palette(self, world: list[tuple]) -> list[tuple]:
        return [_compose(bone.inverse_bind, transform)
                for bone, transform in zip(self._tracks, world, strict=True)]


def load(ba: bytes, index: int = 0, *, fps: float = 40.) -> Clip:
    """Read one looping clip. BA stores frame indices, so fps is supplied
    externally and defaults to the mission tick rate assumed by this demo.
    """
    data = memoryview(ba)
    offset = 0

    def read(record):
        nonlocal offset
        if offset + record.size > len(data):
            raise ValueError("Truncated BA record")
        values = record.unpack_from(data, offset)
        offset += record.size
        return values

    header, magic, version, count, bones, kind = read(_HEADER)
    if (header, magic, version, kind) != (24, 0x244D, 12, 2):
        raise ValueError("Unsupported BA header")
    if not 0 <= index < count or not bones or not isfinite(fps) or fps <= 0:
        raise ValueError("Invalid BA clip, skeleton or playback rate")
    if offset + 4*count > len(data):
        raise ValueError("Truncated BA clip table")
    frames, = _U32.unpack_from(data, offset + 4*index)
    offset += 4*count
    if not frames:
        raise ValueError("Empty BA clip")

    def keys(record, selected):
        nonlocal offset
        size, = read(_U32)
        start = offset
        offset += size * record.size
        if offset > len(data):
            raise ValueError("Truncated BA keyframes")
        if not selected:
            return ()
        sequence = tuple(record.iter_unpack(data[start:offset]))
        # Some rotation tracks were exported with their last key written
        # twice. Drop that one exact copy. Any other repeated time fails below.
        if record is _ROTATION and len(sequence) > 1 and sequence[-1] == sequence[-2]:
            sequence = sequence[:-1]
        previous = -1
        for key in sequence:
            if not previous < key[0] < frames or not all(map(isfinite, key)):
                raise ValueError("Invalid BA keyframe")
            if record is _ROTATION and abs(hypot(*key[1:]) - 1.) > .001:
                raise ValueError("Invalid BA quaternion")
            previous = key[0]
        return sequence

    tracks = []
    indices = {}
    rest = []  # composed bind pose of every bone
    oriented = []
    for _ in range(bones):
        # BA stores all clips of a bone before the next bone. Each header
        # contains inverse global bind, local bind, and decomposed local PRS.
        raw_name, raw_parent, *values = read(_BONE)
        name, parent = (raw.split(b"\0", 1)[0].decode("ascii")
                        for raw in (raw_name, raw_parent))
        if not name or name in indices or (parent and parent not in indices):
            raise ValueError("Invalid BA bone hierarchy")
        if not all(map(isfinite, values)) or abs(hypot(*values[35:39]) - 1.) > .001:
            raise ValueError("Invalid BA bind pose")
        stretch, turned = _bind_stretch(values)
        local = tuple(values[16:32])
        rest.append(_compose(local, rest[indices[parent]]) if parent else local)
        if turned:
            # Confirm the file's own hierarchy against its inverse bind matrix.
            product = _compose(values[:16], rest[-1])
            if any(abs(v - (i % 5 == 0)) > .001 for i, v in enumerate(product)):
                raise ValueError("BA stretched bind pose does not match its inverse")
            oriented.append(name)
        for j in range(count):
            if read(_U32)[0] != 2:
                raise ValueError("Unsupported BA track type")
            positions = keys(_POSITION, j == index)
            rotations = keys(_ROTATION, j == index)
            if read(_U32)[0]:
                raise ValueError("Animated BA scale is unsupported")
            if j == index:
                tracks.append(_Track(indices.get(parent, -1), tuple(values[:16]),
                                     tuple(values[16:32]), tuple(values[35:39]),
                                     positions, rotations, stretch))
        indices[name] = len(indices)
    trailing = len(data) - offset
    if trailing:
        _check_trailing(data[offset:], offset, indices)
    return Clip(fps, frames, tuple(indices), tuple(tracks), trailing, tuple(oriented))

"""Prepare the playable character of one campaign for the private Vulkan scene.

Body skeletons, simulated pieces and weapon skins follow CHARDATA.SOX and
partstable.txt, as observed in the PH missions. Any mission of a protagonist
is accepted: the character archives it receives supply the resources. Every
mesh and texture name comes from the installed SKIN.

The scene carries clip 0 of each combat BA and the mission supplies the live
poses. Approximations of the six characters other than Inphyy:
- A missing simulated piece hangs from a body joint.
- Weapons are rigid: one palette matrix per object that can exist, filled by
  the mission with the absolute root of that object.
"""

from __future__ import annotations

from dataclasses import dataclass

from . import animation, models
from . import prepare as p
from .materials import actor_material


# Limits of the mission interface (mission_campaign.h).
_MATRICES, _PIECES, _WEAPONS, _NAME = 512, 12, 32, 64
# Packs of the same mission that may hold what the four main ones lack.
_MODEL_PACKS = ("res1_res", "res2_res", "res3_res")
_TEXTURE_PACKS = ("res1_tex", "res2_tex", "res3_tex")

_HEAD, _NECK, _SPINE, _PELVIS = "Bip01 Head", "Bip01 Neck", "Bip01 Spine", "Bip01 Pelvis"
_LEFT_HAND, _RIGHT_HAND = "Bip01 L Hand", "Bip01 R Hand"


@dataclass
class Player:
    rig: p.Rig  # First of the scene. Its size is the number of hero matrices.
    model: str  # BM declared by the body SKIN.
    skeleton: str
    type: int  # Unit type of CHARDATA.SOX, not its row.
    # BM, first absolute palette index, joint count, supporting body joint.
    pieces: list[tuple[str, int, int, int]]
    weapons: list[str]  # BM of each possible weapon object, in palette order.


@dataclass(frozen=True)
class _Hero:
    type: int
    body: str  # SKIN
    skeleton: str  # BA
    joints: int
    # SKIN, expected joint count, joint that supports it without physics.
    pieces: tuple[tuple[str, int, str], ...]
    weapons: tuple[str, ...] = ()  # SKIN, one entry per possible object


def _series(pattern: str, last: int, copies: int = 1) -> tuple[str, ...]:
    return tuple(pattern.format(i) for i in range(1, last + 1) for _ in range(copies))


# Briefing order: IN, AS, MY, TY, KL, DW, VI.
_HEROES = (
    # Inphyy's swords other than W3 travel in the trail file, not here.
    _Hero(1002, "C_LP_KF1", "C_LP_KF1", 75,
          (("C_LP_KF1_HAIR", 15, _HEAD), ("C_LP_KF1_MANTLE", 87, _PELVIS))),
    _Hero(1001, "C_LP_KM1", "C_LP_KM", 93,
          (("C_LP_KM1_HAIR", 21, _HEAD), ("C_LP_KM1_MANTLE", 53, _SPINE)),
          _series("C_LP_KM_W{}", 8)),
    # partstable.txt puts the same skin in both hands.
    _Hero(1005, "C_LP_WM1", "C_LP_WM", 94,
          (("C_LP_WM1_CHAIN", 15, _PELVIS), ("C_LP_WM1_CHOTH", 49, _PELVIS),
           ("C_LP_WM1_HAIR", 16, _HEAD), ("C_LP_WM1_NECKLACE", 3, _NECK)),
          _series("C_LP_WM_W{}", 7, copies=2)),
    _Hero(1007, "C_LP_MF1", "C_LP_MF", 91,
          (("C_LP_MF_HAIR", 22, _HEAD), ("C_LP_MF_SKIRT", 33, _PELVIS),
           ("C_LP_MF_HOOD", 3, _HEAD), ("C_LP_MF_L RING", 5, _HEAD),
           ("C_LP_MF_R RING", 5, _HEAD), ("C_LP_MF_CAP", 6, _HEAD)),
          _series("C_LP_MF_W{}", 7)),
    _Hero(1003, "C_LP_PM1", "C_LP_PM", 91,
          (("C_LP_PM1_HAIR", 19, _HEAD), ("C_LP_PM1_LONG_SHAWL", 24, _SPINE),
           ("C_LP_PM1_PENDANT", 1, _NECK), ("C_LP_PM1_SHAWL", 22, _SPINE),
           ("C_LP_PM1_SKIRT", 61, _PELVIS)),
          _series("C_LP_PM_W{}", 7)),
    # W11 to W13 have one mesh and are listed for one hand only.
    _Hero(1006, "C_DP_GB1", "C_DP_GB2", 91,
          (("C_DP_GB1_HAIR", 3, _HEAD), ("C_DP_GB1_MANTLE", 39, _SPINE)),
          _series("C_DP_GB_W_R{}", 7, copies=2)
          + ("C_DP_GB1_W11", "C_DP_GB1_W12", "C_DP_GB1_W13")),
    _Hero(1004, "C_DP_TR1", "C_DP_TR", 85,
          (("C_DP_TR_CHAIN", 22, _PELVIS), ("C_DP_TR_CLOTH", 25, _PELVIS),
           ("C_DP_TR_LHANDCHAIN", 7, _LEFT_HAND), ("C_DP_TR_RHANDCHAIN", 7, _RIGHT_HAND)),
          ("P_MP_TR06_W", "P_PL_ET13_W1", "P_PL_ET14_W1")),
)


def trail_weapons(kind: int) -> tuple[str, ...]:
    """BM of each weapon object of a unit type, in the order of Player.weapons.

    The weapon SKINs of the four classes with their own trail file declare the
    BM of the same name, which that file verifies again. Inphyy lists none
    here: those swords travel in the V4 trail file.
    """
    for hero in _HEROES:
        if hero.type == kind:
            return tuple(f"{skin}.BM".upper() for skin in hero.weapons)
    raise ValueError(f"Unknown hero type {kind}")


def build(campaign: int, origin, actors, costumes, arms, metals, texture, batches,
          archive=None) -> Player:
    """Append the hero draws of one campaign to batches and describe its palette.

    campaign is the briefing index. actors and costumes are the char_res and
    char_tex archives of any mission of that protagonist, not only the PH one.
    arms and metals are res_weapons and tex_weapons.
    archive(suffix) opens another pack of the same mission and is only called
    for a resource that the four archives do not contain.
    """
    if not 0 <= campaign < len(_HEROES):
        raise ValueError(f"Unknown campaign {campaign}")
    hero = _HEROES[campaign]
    opened = {}

    def locate(source, name, packs):
        if name in source:
            return source
        for suffix in packs if archive is not None else ():
            if suffix not in opened:
                try:
                    opened[suffix] = archive(suffix)
                except FileNotFoundError:
                    opened[suffix] = None
            if opened[suffix] is not None and name in opened[suffix]:
                return opened[suffix]
        raise ValueError(f"Missing {name} for the hero of campaign {campaign}")

    def read(source, name):
        return locate(source, name, _MODEL_PACKS)[name]

    def mesh(source, skin):
        """BM name, textured parts with their declared maps, and every part."""
        data = read(source, skin + ".SKIN")
        bm, materials = models.materials(data)
        parts = models.load(read(source, bm), data)
        textured = [part for part in parts if part.texture]
        if not textured:
            raise ValueError(f"No visible mesh in {skin}")
        visible = [(part, materials[part.material]) for part in textured]
        for part, maps in visible:
            if not maps or maps[0] != part.texture:
                raise ValueError(f"Unexpected diffuse map on {skin}: {part.name}")
        if len(bm) >= _NAME:
            raise ValueError(f"Model name too long: {bm}")
        return bm, visible, parts

    def images(source, maps):
        return [texture(locate(source, name.removesuffix(".DDS") + ".36T", _TEXTURE_PACKS), name)
                for name in maps]

    def draw(part, maps, source, bones):
        # The second map is the gloss and the third the normal map.
        batches.append(p.Draw(p.ACTOR, p.shaded_vertices(part), part.indices,
                              p.transform(origin), images(source, maps), bones,
                              actor_material(part.authored)))

    if hero.type == 1002:
        return _inphyy(hero, actors, costumes, arms, metals, mesh, draw)

    skeleton = hero.skeleton + ".BA"
    clip = animation.load(read(actors, skeleton))
    if clip.bones != hero.joints:
        raise ValueError(f"Unexpected joint count in {skeleton}")
    rig = p.Rig(clip, [])
    joints = {name.casefold(): i for i, name in enumerate(clip.names)}

    model, visible, _ = mesh(actors, hero.body)
    for part, maps in visible:
        draw(part, maps, costumes, p.skinning(part, clip, ""))

    pieces = []
    for skin, count, support in hero.pieces:
        bm, visible, parts = mesh(actors, skin)
        parent = joints[support.casefold()]
        first = rig.size
        slots = {}
        # Palette order of the object: first use of each name, in BM part order.
        for part in parts:
            for name in part.bone_names:
                if name not in slots:
                    slots[name] = rig.size
                    rig.fallback.append(joints.get(name.casefold(), parent))
        # A piece without its own palette still needs one matrix for its root.
        if not slots and count == 1:
            slots[""] = rig.size
            rig.fallback.append(parent)
        if len(slots) != count:
            raise ValueError(f"Unexpected joint count in {bm}: {len(slots)}")
        for part, maps in visible:
            if part.bones:
                bones = p.skinning(part, clip, "", slots)
            else:
                # A rigid mesh follows the matrix of the only joint of its piece.
                if count != 1:
                    raise ValueError(f"Rigid mesh in a jointed piece: {bm}")
                bones = p.rigid(first, part)
            draw(part, maps, costumes, bones)
        pieces.append((bm, first, count, parent))

    weapons, meshes = [], {}
    for skin in hero.weapons:
        if skin not in meshes:
            meshes[skin] = mesh(arms, skin)
        bm, visible, _ = meshes[skin]
        index = rig.size
        rig.fallback.append(0)  # Collapsed by the renderer while not in use.
        for part, maps in visible:
            draw(part, maps, metals, p.rigid(index, part))
        weapons.append(bm)

    if rig.size > _MATRICES or len(pieces) > _PIECES or len(weapons) > _WEAPONS:
        raise ValueError("Hero exceeds the mission limits")
    return Player(rig, model, skeleton, hero.type, pieces, weapons)


def _inphyy(hero, actors, costumes, arms, metals, mesh, draw):
    """The validated V4 layout: same draws, textures, order and palette."""
    skeleton = hero.skeleton + ".BA"
    clip = animation.load(actors[skeleton])
    if clip.bones != 75 or clip.names[65] != "Dummy_WP_R":
        raise ValueError("Unexpected player skeleton")
    rig = p.Rig(clip, ["Dummy_WP_R"])
    model, pieces = "", []
    for skin, accessory, count in ((hero.body, "", 0), (hero.pieces[0][0], "_HAIR", 15),
                                   (hero.pieces[1][0], "_MANTLE", 87)):
        bm, visible, parts = mesh(actors, skin)
        first = rig.size
        physics = rig.register_piece(parts, accessory, count) if accessory else None
        for part, maps in visible:
            draw(part, maps, costumes, p.skinning(part, clip, accessory, physics))
        if accessory:
            support = _HEAD if accessory == "_HAIR" else _PELVIS
            pieces.append((bm, first, count, clip.names.index(support)))
        else:
            model = bm

    # W3 stays in the scene, on the right-hand socket, as the trail reader expects.
    _, visible, _ = mesh(arms, "C_LP_KF_W3")
    for part, maps in visible:
        draw(part, maps, metals, p.rigid(clip.bones, part))
    return Player(rig, model, skeleton, hero.type, pieces, [])

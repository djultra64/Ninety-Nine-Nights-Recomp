#pragma once

// Immutable scene descriptions are published only after the corresponding
// geometry is resident. U never needs to open a file or consult the GPU.
#include "mission_format.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <string_view>
#include <vector>

namespace n3::mission {

// An exact, reversible key, not a hash. A filename in guest memory is never
// passed to a filesystem API. Eight bytes cover all shipped BSMAP stems.
using MapKey = std::uint64_t;
constexpr MapKey map_key(std::string_view stem) noexcept {
    if (stem.empty() || stem.size() > 8) return 0;
    MapKey key = 0;
    for (std::size_t i = 0; i < stem.size(); ++i) {
        auto c = stem[i];
        if (c >= 'a' && c <= 'z') c -= 'a'-'A';
        if (!(c == '_' || (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'))) return 0;
        key |= MapKey(c) << (8*i);
    }
    return key;
}

// Separate model substitutions and independent rigid objects from CHARDATA
// rows. Neither range can enter through an unverified actor kind.
// CHARDATA Second Job Index selects an animation set. The role keeps the
// original actor's class and clothing, with the second set of hand meshes.
struct JobChange {
    std::uint32_t source, target, actor_class;
};
inline constexpr std::array<JobChange, 5> kSecondJobs{{
    {13, 7, 3}, {30, 28, 3}, {34, 84, 0}, {64, 62, 3}, {88, 85, 3},
}};
inline constexpr std::uint32_t kFirstJobModel = 0x40000001u;
constexpr bool second_job(std::uint32_t kind) noexcept {
    return kind - kFirstJobModel < kSecondJobs.size();
}

inline constexpr std::uint32_t kBrokenCatapult = 0x40000020u;
inline constexpr std::uint32_t kShotBase = 0x40010000u;
inline constexpr std::uint32_t kWaterBomb = kShotBase + 4;
inline constexpr std::uint32_t kRyvius = kShotBase + 5;
inline constexpr std::uint32_t kThrowFirst = kShotBase + 6;
inline constexpr std::uint32_t kThrowLast = kShotBase + 8;
inline constexpr std::uint32_t kThrowClass = 0x82046C14u;
inline constexpr std::uint32_t kRyviusSlots = 46;
inline constexpr std::uint32_t kRyviusClass = 0x820467F8u;
inline constexpr std::uint32_t kArrowClass = 0x82046B28u;
inline constexpr std::uint32_t kCatapultShotClass = 0x82046C94u;
inline constexpr std::uint32_t kWaterBombClass = 0x82046D80u;
inline constexpr std::uint32_t kSquadSlots = 1u << 15;
constexpr bool throw_kind(std::uint32_t kind) noexcept {
    return kind >= kThrowFirst && kind <= kThrowLast;
}

constexpr bool projectile_kind(std::uint32_t kind) noexcept {
    return (kind > kShotBase && kind <= kWaterBomb) || throw_kind(kind);
}

constexpr bool rigid_effect_kind(std::uint32_t kind) noexcept {
    return projectile_kind(kind) || kind == kRyvius;
}

// Shared order for the guest handle lookup and the private scene reader.
// N3VKT003 stores the first three slots. N3VKT004 adds the default beam
// to profiles which already have three named attack textures.
namespace detail {
constexpr std::array<std::string_view, 4> CampaignTrailTextures(std::uint32_t type) {
    constexpr auto fallback = "FX0080_SWORDTRAIL_X_01.DDS";
    switch (type) {
    case 1001: return {"ASPHARR_SWORDTRAIL01.DDS", "ASPHARR_SWORDTRAIL02.DDS", fallback};
    case 1003: return {"KLARRANN_SWORDTRAIL01.DDS", "KLARRANN_SWORDTRAIL02.DDS", fallback};
    case 1005: return {"MYIFEE_SWORDTRAIL01.DDS", "MYIFEE_SWORDTRAIL02.DDS", "MYIFEE_SWORDTRAIL03.DDS", fallback};
    case 1006: return {"DWINGVATT_SWORDTRAIL01.DDS", "DWINGVATT_SWORDTRAIL02.DDS", "DWINGVATT_SWORDTRAIL03.DDS", fallback};
    default: return {};
    }
}
}  // namespace detail

// Up to two simultaneous signals on each of the two emitters.
inline constexpr unsigned kArcCount = 4;
inline constexpr unsigned kPlayerMatrices = 512;
inline constexpr unsigned kMaxPieces = 12;
inline constexpr unsigned kMaxWeapons = 32;
using Name = std::array<char, 64>;

inline std::string_view name_of(const Name& name) noexcept {
    return {name.data(), static_cast<std::size_t>(std::find(name.begin(), name.end(), '\0') - name.begin())};
}

struct PieceSpec {
    Name model{};
    std::uint32_t first{}, count{}, parent{};
    bool operator==(const PieceSpec&) const = default;
};

struct PlayerSpec {
    Name model{}, skeleton{};
    std::uint32_t joints{}, type{}, sockets{};
    std::vector<PieceSpec> pieces;
    // Index + 1 selects a group of weapon meshes. Zero means empty hands.
    std::vector<Name> weapons;
    bool operator==(const PlayerSpec&) const = default;
};

// The model-wide order is independent of both the rigid fallback and
// the local bone numbers of an individual garment submesh.
struct GarmentLayout {
    std::uint32_t kind;
    std::string_view skin;
    std::uint32_t joints;
};
inline constexpr GarmentLayout kGarments[] = {
    {0, "C_LP_KM1_MANTLE.SKIN", 53}, {4, "C_LP_WM1_CHOTH.SKIN", 49},
    {3, "C_LP_PM1_SHAWL.SKIN", 22}, {3, "C_LP_PM1_SKIRT.SKIN", 61},
    {45, "C_LN_CL_SKIRT.SKIN", 33},
};

struct GarmentSpec {
    std::uint32_t piece{}, variant{};
    Name model{}, skin{};
    std::vector<Name> joints;
    bool operator==(const GarmentSpec&) const = default;
};

struct UnitSpec {
    std::uint32_t kind{}, actor_class{}, joints{}, rig{};
    Name skeleton{};
    // Optional SKIN basenames in draw-range order. Single-choice pieces
    // require neither a name lookup nor a list here.
    std::vector<std::vector<Name>> skins;
    std::vector<GarmentSpec> garments;
    bool operator==(const UnitSpec&) const = default;
};

// Rows of the BSMAP object section that the game can break, open, move or
// remove. The preparer leaves them out of the scenery. Every one is drawn from
// its own live state. The bounds are above the largest mission, and the loader
// rejects a scene beyond them, so that nothing is ever left out at run time.
inline constexpr std::uint32_t kNone = UINT32_MAX;
inline constexpr std::uint32_t kMaxProps = 2048;        // VG_KL has 1,982.
inline constexpr std::uint32_t kMaxPropPoses = 12 * 1024;  // All wrecks of VG_DW at once.
inline constexpr std::uint32_t kMaxPropModels = 256, kMaxPropMatrices = 4096;
// Fixed pieces drawn at once in front of the player. The rest stay opaque.
inline constexpr std::uint32_t kMaxAttenuated = 1024;

enum class PropClass : std::uint32_t {
    breakable = 1, door, trap, chest, dynamic, pickup,
    mill  // Breakable, with a clip that never stops.
};
// Breakables of subtypes 2 and 8. Modes 0 to 2 are the authored ones: only the
// fixed pieces stay, everything fades, or the whole wreck stays.
inline constexpr std::uint32_t kPropBridge = 3, kPropStone = 4;

enum class PropShown : std::uint8_t {
    intact,
    hidden,
    broken,   // The whole wreck, with one live matrix per joint.
    remains,  // The fixed pieces of the wreck, at the root of the row.
    both      // The remains, while the other pieces of the wreck fade out.
};

struct PropModel {
    Name name{};             // BM behind the live object.
    std::uint32_t joints{};  // Joint union of the BM. Zero for a rigid model.
    std::uint32_t clips{};
    std::array<std::uint32_t, 4> frames{};
    std::uint32_t matrix{}, moving{};       // Baked poses, by clip, frame and moving joint.
    std::uint32_t first_piece{}, pieces{};  // Range of Profile::prop_pieces.
    bool operator==(const PropModel&) const = default;
};

// A mesh that follows a single joint. Its batch names the instance ranges.
struct PropPiece {
    std::uint32_t batch{};
    std::uint32_t joint{};  // kNone follows the root. A moving joint in models with clips.
    bool keep{};            // Part of PropShown::remains.
    bool operator==(const PropPiece&) const = default;
};

struct PropRow {
    std::uint32_t ordinal{};  // Index in the game's own table of objects.
    PropClass kind{};
    std::uint32_t mode{}, intact{}, broken{};  // broken is kNone without a wreck.
    bool shadow{};
    bool fades{};  // Between the player and the camera.
    Matrix root{};
    bool operator==(const PropRow&) const = default;
};

// Models of the engine cutscenes. The game animates them. Each one lists its
// joints by name, in the order of the palette that its vertices expect.
inline constexpr std::uint32_t kMaxSceneModels = 256, kMaxSceneJoints = 128;
enum class SceneRole : std::uint32_t { body = 1, rigid = 2, cloth = 4 };
struct SceneModel {
    Name skin{}, model{};
    SceneRole role{};
    std::vector<Name> joints;  // A rigid model has a single unnamed one, itself.
    std::uint32_t anchor{kNone};  // Cloth only. Joint of the wearer's own model.
    std::uint32_t range{};        // Zero based opaque instance range. The fading one follows it.
    bool operator==(const SceneModel&) const = default;
};

// Shared particle catalog, resident for the whole visit. The draw thread
// may use it without acquiring any graphics handles or reading files.
inline constexpr std::uint16_t kMissingTexture = 0xffff;
inline constexpr std::uint32_t kParticleTextures = 256;
inline constexpr std::uint32_t kParticleFamilies = 512;
inline constexpr std::uint32_t kParticleChildren = 64;
struct ParticleTexture {
    Name name{};
    std::uint16_t width{}, height{}, depth{}, format{};
    bool volume{};
    bool operator==(const ParticleTexture&) const = default;
};

struct ParticleFamily {
    Name name{};
    std::vector<std::uint16_t> slots;
    std::uint64_t history_mask{};  // One bit per child, independent of texture sharing.
    bool operator==(const ParticleFamily&) const = default;
};

struct EffectModel {
    Name skin{}, model{};
    std::uint32_t part{}, vertices{}, indices{}, texture{};
    bool operator==(const EffectModel&) const = default;
};

struct ParticleCatalog {
    std::vector<ParticleTexture> textures;
    std::vector<ParticleFamily> families;
    std::vector<ParticleTexture> mesh_textures;
    std::vector<EffectModel> meshes;
    bool operator==(const ParticleCatalog&) const = default;
};

struct Profile {
    MapKey key{};
    std::uint32_t groups{};
    std::vector<std::uint32_t> group_ids;
    PlayerSpec player;
    std::vector<UnitSpec> types;
    std::uint32_t prop_count{};
    std::vector<PropModel> prop_models;
    std::vector<PropPiece> prop_pieces;
    std::vector<PropRow> prop_rows;  // Ascending by ordinal.
    std::vector<Matrix> prop_matrices;
    std::vector<SceneModel> scene_models;  // Ascending by SKIN.
    ParticleCatalog particles;
    bool operator==(const Profile&) const = default;

    const UnitSpec* unit(std::uint32_t kind) const noexcept {
        const auto it = std::lower_bound(types.begin(), types.end(), kind,
            [](const UnitSpec& type, std::uint32_t id) { return type.kind < id; });
        return it != types.end() && it->kind == kind ? &*it : nullptr;
    }

    const SceneModel* scene_model(std::string_view skin) const noexcept {
        const auto it = std::lower_bound(scene_models.begin(), scene_models.end(), skin,
            [](const SceneModel& model, std::string_view name) { return name_of(model.skin) < name; });
        return it != scene_models.end() && name_of(it->skin) == skin ? &*it : nullptr;
    }

    // Matrices that a row owns in PropFrame::poses while it shows this state.
    std::uint32_t prop_poses(const PropRow& row, PropShown shown) const noexcept {
        if (shown == PropShown::broken || shown == PropShown::both)
            return row.broken < prop_models.size() ? prop_models[row.broken].joints : 0;
        return shown == PropShown::intact &&
               (row.kind == PropClass::chest || row.kind == PropClass::dynamic) ? 1 : 0;
    }

    // Model space pose of a moving joint. Null outside of the baked clips.
    const Matrix* prop_pose(const PropModel& model, std::uint32_t clip, std::uint32_t frame,
                            std::uint32_t joint) const noexcept {
        if (clip >= model.clips || frame >= model.frames[clip] || joint >= model.moving) return nullptr;
        for (std::uint32_t i = 0; i < clip; ++i) frame += model.frames[i];
        return &prop_matrices[model.matrix + frame * model.moving + joint];
    }
};

struct PlayerParts {
    std::array<Matrix, kPlayerMatrices> matrices;
    std::array<Matrix, kMaxPieces> roots;
    std::uint32_t worn{};     // Clothing proven present, with or without a palette.
    std::uint32_t valid{};    // Subset of worn with a palette of this bank.
    std::uint32_t visible{};  // Weapons with a root of this bank.
    std::uint32_t missing{};  // Other visible weapons, with an ID but no published root.
    // visible | missing owns the IDs. Publish only when missing is zero.
    std::array<std::uint32_t, kMaxWeapons> identities;
    // Body joint that carries each weapon, or UINT32_MAX when it lies loose.
    std::array<std::uint32_t, kMaxWeapons> weapon_joint;
    std::array<Matrix, kMaxWeapons> weapons;
};

// Single writer U requests a map. Only the loader sleeps. A stop is final,
// even if U was already copying its last update at shutdown.
class Selection {
public:
    static constexpr MapKey stop = ~MapKey{};
    std::atomic<MapKey> requested{};
    std::atomic<const Profile*> resident{};
    // A -> B -> A must also wake a loader that was finishing the first A.
    std::atomic<std::uint64_t> revision{};

    void signal() noexcept {
        revision.fetch_add(1, std::memory_order_release);
        revision.notify_one();
    }

    const Profile* select(MapKey key) noexcept {
        auto before = requested.load(std::memory_order_relaxed);
        if (before == stop || key == stop) return nullptr;
        if (before != key) {
            if (!requested.compare_exchange_strong(before, key, std::memory_order_release)) return nullptr;
            signal();
        }
        const auto* p = resident.load(std::memory_order_acquire);
        return p && p->key == key ? p : nullptr;
    }
    bool matches() const noexcept {
        const auto* p = resident.load(std::memory_order_acquire);
        return p && p->key == requested.load(std::memory_order_acquire);
    }
    void close() noexcept {
        requested.store(stop, std::memory_order_release);
        signal();
    }
};

}  // namespace n3::mission

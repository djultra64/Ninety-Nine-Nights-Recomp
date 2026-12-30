#pragma once

#include "fps60/mission_format.h"
#include "scene.h"

namespace n3::mission {
struct World;
}

namespace n3::vk_scene {

struct PlayerView {
    std::uint32_t serial, identity, flags;
    float fov, near_z, far_z, aspect;
    std::uint32_t mode;
    Mat4 camera, root;
};

// What one bank allows drawing of the player. The camera never depends on it.
enum class Body : std::uint8_t {
    absent,
    rest,   // A live root with the idle palette of the rig.
    posed
};

struct PlayerPose {
    PlayerView player;
    std::size_t first, second;
    std::uint64_t fraction_ns;  // Of the body. Zero draws the first endpoint as is.
    Body body{Body::posed};
    bool cinema{};  // Drawn by an engine cutscene, away from the player.
};

Mat4 socket_bind(const Rig& rig, std::size_t slot);

// A private clip of source transforms. No frames or original GPU commands.
struct Motion {
    std::vector<mission::Record> records;
    Mat4 grip_bind{};
    double duration{};
    std::size_t skipped{};

    static Motion load(const std::filesystem::path& path, const Scene& scene);
    explicit Motion(const Scene& scene);
    bool single(const mission::Record& record);
    bool pair(const mission::Record& a, const mission::Record& b);
    // False only without a usable camera, or across a cut for a pair.
    bool single(const mission::World& world);
    bool pair(const mission::World& a, const mission::World& b);
    void append(const mission::Record& record);
    // The selection is valid until the next successful update of this Motion.
    PlayerPose at(double seconds) const;
    void pose(const Scene& scene, const PlayerPose& sample, Frame& frame) const;

private:
    struct Piece {
        std::uint32_t first, count, parent;
    };

    struct LiveSample {
        PlayerView player;
        std::array<Mat4, mission::kPlayerMatrices> matrices;
        std::array<Mat4, mission::kMaxPieces> roots;
        std::array<std::uint32_t, mission::kMaxWeapons> identities;
        // Only what may be read from this bank. For the legacy rig, valid
        // holds the flags of the two cloth pieces.
        std::uint32_t worn, valid, visible;
        Body body;
        bool cinema;
    };

    void save(const mission::World& world, std::size_t index);
    void pose_live(const Scene& scene, const PlayerPose& sample, Frame& frame) const;
    void pose_weapons(const Scene& scene, const PlayerPose& sample, Frame& frame) const;

    std::size_t joints_{}, pieces_{}, weapon_first_{}, weapons_{};
    std::array<Piece, mission::kMaxPieces> layout_{};
    // Stream may recycle its banks even while Battle reuses the accepted pair.
    std::array<LiveSample, 2> live_{};
    std::size_t worlds_{};  // Zero while the source is a list of records.
    bool blend_body_{};
    std::uint32_t blend_pieces_{}, blend_weapons_{};
};

#ifdef __linux__
// Bounded live experiment for the standalone viewer. Consume complete records as the producer appends
// them, without requiring an IPC service or access to its address space.
class Follow {
public:
    Follow(const std::filesystem::path& path, const Scene& scene);
    ~Follow();
    Follow(const Follow&) = delete;
    Follow& operator=(const Follow&) = delete;
    bool update();
    Motion motion;
private:
    std::filesystem::path path_;
    int fd_{-1};
};
#endif

}  // namespace n3::vk_scene

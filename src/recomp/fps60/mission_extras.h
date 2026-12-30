#pragma once

// Elements of the world that the game draws outside of the scene graph: rings
// and arrow of the selected squads, ribbons, sprites, light shafts and the lens
// flare. By value, one set per 25 ms step. Every element is optional: one that
// cannot be read is left empty and counted, never a reason to reject the world.
#include "mission_campaign.h"
#include "mission_format.h"

#include <array>
#include <cstdint>

namespace n3::mission {

// Ring glued to the ground under one living soldier, white and additive.
struct GroundMark {
    std::uint32_t handle{};
    float x{}, z{}, radius{};
};

struct GroundMarks {
    // The game draws the enemy squad first, with GUARDIANTARGET. The rest are
    // of the two guards, with GUARDIAN.
    std::uint32_t count{}, targets{};
    std::array<GroundMark, 256> list;
};

// Orange model over the assigned enemy squad. It hangs 300 units above the ground.
struct TargetArrow {
    static constexpr std::uint32_t kJoints = 16;
    std::uint32_t object{};  // Graphic ID, only to match two banks. Its root is valid if `on`.
    std::uint32_t joints{};  // Zero selects the rest pose.
    bool on{};
    Matrix root;
    std::array<Matrix, kJoints> palette;
};

// Xenos numbers, as the game keeps them: 0 ZERO, 1 ONE, 4 SRC_COLOR, 6 SRC_ALPHA,
// 7 ONE_MINUS_SRC_ALPHA. Op 0 is an addition.
struct StripBlend {
    std::uint8_t op{}, source{6}, target{7};
    bool operator==(const StripBlend&) const = default;
};

struct LinePoint {
    std::array<float, 3> position, direction;
};

enum class LineKind : std::uint8_t {
    batch = 13,  // The whole strip is sent again in every step. No directions.
    trail = 15   // One more point per step, and the oldest expires.
};

struct Line {
    std::uint16_t slot{};  // Manager slot. With `born` it identifies the ribbon.
    std::uint8_t priority{};
    LineKind kind{};
    bool animated{};    // TWIST textures: a volume that advances with the clock.
    bool normalized{};  // batch: the texture covers the length instead of 40 units.
    StripBlend blend{};
    Name texture{};
    float width{}, step{}, alpha{1.f}, period{};  // Period of the volume, in steps.
    std::uint32_t first{}, count{};  // In LineBatch::points, oldest first.
    std::uint32_t capacity{};
    // Step counters. The newest point belongs to `stamp`, the clock of the shader
    // stands at `pushed`, and `life` is how much of the ribbon is still alive.
    std::uint32_t born{}, pushed{}, stamp{};
    float life{};
};

struct LineBatch {
    static constexpr std::uint32_t kLines = 512, kPoints = 8192, kLinePoints = 256;
    std::uint32_t count{}, used{}, dropped{};
    std::array<Line, kLines> list;
    std::array<LinePoint, kPoints> points;
};

// Class 0, the SimpleTrail behind a blade of any actor. The game joins the points of
// one swing with a spline, and predicts the point after each one for its last tangent.
struct BladePoint {
    std::array<float, 3> base, tip, next_base, next_tip;
    std::uint32_t tick{};
};

struct BladeTrail {
    static constexpr std::uint32_t kPoints = 100;
    std::uint16_t slot{};  // Manager slot. With `start` it identifies the swing.
    std::uint8_t priority{};
    StripBlend blend{0, 1, 1};
    Name texture{}, normals{};  // The second bends the background. Empty if it cannot be read.
    std::uint32_t start{};  // Tick of the swing.
    float life{};           // Steps.
    std::uint32_t count{};
    std::array<BladePoint, kPoints> points;  // Oldest first.
};

struct BladeTrails {
    static constexpr std::uint32_t kTrails = 16;
    std::uint32_t count{}, dropped{}, now{};
    std::array<BladeTrail, kTrails> list;
};

// Class 17. Camera facing squares, sent again in every step.
struct SpriteGroup {
    std::uint16_t slot{};
    std::uint8_t priority{};
    StripBlend blend{};
    Name texture{};
    float radius{}, alpha{1.f};
    std::uint32_t first{}, count{};
};

struct SpriteBatch {
    static constexpr std::uint32_t kGroups = 32, kPoints = 1024, kGroupPoints = 100;
    std::uint32_t count{}, used{}, dropped{};
    std::array<SpriteGroup, kGroups> list;
    std::array<std::array<float, 3>, kPoints> points;
};

// Class 30. Only the shafts of trees that the game found in view.
struct LightShaft {
    std::array<float, 3> position, direction;  // Unit direction, down the shaft.
    float length{}, width{};
    std::uint32_t texture{};  // P_FR_SS00, P_FR_SS01, PL_SUN_M01, PL_SUN_M02.
};

// Sun streaks around the eye. Offsets from it, already scaled.
struct SunRay {
    std::array<float, 3> from, to;
    float width{};
};

// What the reader of class 30 could not accept. Named by the renderer in the causes.
enum class ShaftFault : std::uint8_t {
    list, record, count, texture, size, direction, place, room,  // Trees.
    ray_state, ray_ends, ray_width                               // Streaks.
};

struct LightShafts {
    static constexpr std::uint32_t kShafts = 2048, kRays = 26;
    std::uint32_t count{}, dropped{};
    std::uint32_t faults{};  // Bits of ShaftFault.
    std::uint16_t slot{};
    std::uint8_t priority{};
    bool rays_on{};
    std::array<LightShaft, kShafts> list;
    std::array<SunRay, kRays> rays;  // Even ones use PL_SUN_M01 and odd ones PL_SUN_M02.
};

// Class 9. Point sprites that rise from the ground around an earth orb. The
// game scatters two grids at random when it creates them, so only what they are
// made from is here.
struct StoneLayer {
    std::uint32_t count{};           // Per side of the grid.
    float extent{};                  // Half a side.
    std::array<float, 2> jitter{};   // Range of the first height.
    std::array<float, 2> size{};     // Range of the point size.
    float lift{};                    // Height gained since then.
};

struct StoneField {
    std::uint16_t slot{};
    std::uint8_t priority{};
    std::uint8_t state{};  // 1 and 2 rise. In 3 they fly to `inhale` by `pull`.
    float pull{};
    std::array<float, 3> centre{}, inhale{};
    std::array<StoneLayer, 2> layers{};
};

struct StoneFields {
    static constexpr std::uint32_t kFields = 8;
    std::uint32_t count{}, dropped{};
    std::array<StoneField, kFields> list;
};

// Class 10. Two copies of the ORBSPARKCLOUD model, solid and as points, in the same pose.
struct SparkCloud {
    static constexpr std::uint32_t kJoints = 87;
    std::uint16_t slot{};
    std::uint8_t priority{};
    std::uint32_t object{};  // Graphic ID of the points, to match two banks.
    float cursor{};  // Frame of the clip that this step poses.
    float fade{1.f};
    Matrix points{}, solid{};
    std::array<Matrix, kJoints> palette;
};

struct SparkClouds {
    static constexpr std::uint32_t kClouds = 4;  // The wind orb makes two at most.
    std::uint32_t count{}, dropped{};
    std::array<SparkCloud, kClouds> list;
};

// Class 3, FakeLiquid. A sheet of water that the game moves on the CPU as it draws it. Points
// by rows. The normals are not here, because they follow from the points.
struct Liquid {
    std::uint16_t slot{};
    std::uint8_t priority{};
    bool flat{};              // The clear one, of DIFFUSE4WATER.DDS. The other uses SWIZZLE_VOL.DDS.
    std::uint32_t side{};     // Points of a row, and rows.
    float elapsed{}, life{};  // Draws.
    std::uint32_t first{};    // In Liquids::points.
};

struct Liquids {
    static constexpr std::uint32_t kLiquids = 4, kSide = 100, kPoints = kSide * kSide + 3 * 50 * 50;
    std::uint32_t count{}, used{}, dropped{};
    std::array<Liquid, kLiquids> list;
    std::array<std::array<float, 3>, kPoints> points;
};

struct LensFlare {
    bool on{};
    std::uint8_t priority{};
    std::uint16_t slot{};
    std::array<float, 3> sun{};  // Unit world direction towards the sun.
};

struct ExtraFaults {
    std::uint32_t ground{}, arrow{}, lines{}, sprites{}, shafts{}, flare{}, stones{}, sparks{}, blades{}, liquids{};
};

struct Extras {
    GroundMarks marks;
    TargetArrow arrow;
    LineBatch lines;
    BladeTrails blades;
    SpriteBatch sprites;
    LightShafts shafts;
    LensFlare flare;
    StoneFields stones;
    SparkClouds sparks;
    Liquids liquids;
    // Classes 0 to 34 drawn in this step that nothing here reads. Bit 63 is a
    // class that the game's own factory does not create.
    std::uint64_t unknown_classes{};
    ExtraFaults faults{};

    void clear() noexcept {
        marks.count = marks.targets = 0;
        arrow.on = false;
        arrow.joints = 0;
        lines.count = lines.used = lines.dropped = 0;
        blades.count = blades.dropped = blades.now = 0;
        sprites.count = sprites.used = sprites.dropped = 0;
        shafts.count = shafts.dropped = shafts.faults = 0;
        shafts.rays_on = false;
        flare = {};
        stones.count = stones.dropped = sparks.count = sparks.dropped = 0;
        liquids.count = liquids.used = liquids.dropped = 0;
        unknown_classes = 0;
        faults = {};
    }
};

}  // namespace n3::mission

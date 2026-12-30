#pragma once

#include "fps60/mission_campaign.h"
#include "fps60/mission_extras.h"
#include "fps60/mission_particles.h"
#include "fps60/mission_screen.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace n3::vk_scene {

using Mat4 = std::array<float, 16>;  // Column-major. Translation starts at element 12.
using Vec4 = std::array<float, 4>;

struct Image {
    std::uint32_t width{}, height{};
    std::vector<std::uint8_t> rgba;
    std::uint32_t layers{1};  // Six tightly packed faces for a reflection cube.
    std::uint32_t depth{1};   // Contiguous Z slices for a 3D texture.
    bool volume{};            // A one-slice 3D image still needs a 3D view.
};
Image decode_particle_texture(std::span<const std::uint8_t> payload);
Image decode_texture(std::span<const std::uint8_t> payload, bool allow_volume_and_cube = false);

// The input adapter and renderer share these host types only. No guest pointers.
struct Vertex {
    float position[3], normal[3], uv[2];
    std::uint32_t diffuse, emissive;  // For actors and props, emissive holds material flags.
    std::uint16_t joints[4];
    float weights[4];
};
static_assert(sizeof(Vertex) == 64);

enum class Kind : std::uint32_t {
    terrain = 0, prop = 1, actor = 2, sky = 3, grass = 4, trail = 5, water = 6, lava = 7,
    // Resolved from validated bindings, never read as raw batch tags.
    waterglass = 8, ryvius = 9, particle = 10, effect = 11,
    rain = 12, snow = 13, area_fog = 14,
    orb = 15  // Of an epilogue: cube, volume and the resolved world, as Ryvius.
};

// Authored lighting of a mesh. Parameters XY map world XZ to the terrain
// light map. Z is the strength of the selected effect and W scales the far
// fog distance of swaying lava. Diffuse W is the strength of the normal map
// and specular W selects the reflection cube, 0 or 1. 2 means no reflection.
struct PlacedLight {
    Vec4 ambient{1, 1, 1, 1}, diffuse{1, 1, 1, 1}, specular{1, 1, 1, 1}, parameters{0, 0, 0, 1};
    bool operator==(const PlacedLight&) const = default;
};
enum class Finish : std::uint32_t {
    standard, ambient, diffuse, specular, bump, reflect, magma, sway,
    reflect_specular, bump_reflect, bump_reflect_specular,
    specular_morph, reflect_morph
};
constexpr bool bumped(Finish f) {
    return f == Finish::bump || f == Finish::bump_reflect || f == Finish::bump_reflect_specular;
}
constexpr bool reflective(Finish f) {
    return f == Finish::reflect || (f >= Finish::reflect_specular && f != Finish::specular_morph);
}

struct Batch {
    Kind kind;
    std::uint32_t first_index, index_count, first_instance, instance_count;
    // Terrain uses five tiles, blend map and light map. Actors use base/specular/normal.
    std::array<std::uint32_t, 7> textures;
    std::uint32_t weapon{};  // 1..8 for the player's mutually exclusive swords.
    // 1-based frame instance range. Zero keeps the baked instances. A PropPiece
    // has a pair of its own, and the batches of a SceneModel share theirs.
    std::uint32_t crowd{};
    std::uint32_t fade_crowd{};  // Separate range of this mesh in the alpha pass.
    bool translucent{};
    bool shadowless{};  // A fixed object whose shadow is only in the light map.
    float opacity{1.f}, specular_power{};
    Finish finish{};
    PlacedLight material{};
};

struct Rig {
    std::uint32_t size, frames, phases, base{}, joints{};
    std::vector<std::uint32_t> sockets;
    std::vector<Mat4> poses;
};

// One row for all the equipment and body parts worn by a single unit.
// Palette is relative to the start of the per-frame unit buffer.
struct Soldier {
    std::uint32_t group, slot, kind, rig, palette{};
    // The two selectable guardian squads can replace their swords with bows.
    std::uint32_t bow_rig{}, bow_palette{};
};

// At most 100 original steps are alive, with three strips between two
// consecutive grips. The last strip ends on the sword of the current frame.
inline constexpr std::uint32_t trail_steps = 100, trail_parts = 3;
inline constexpr std::uint32_t strips_per_channel = trail_steps * trail_parts;
inline constexpr std::uint32_t max_strips = mission::kArcCount * strips_per_channel;

struct Blade {
    Vec4 base{}, tip{};
};

struct Trail {
    std::array<Blade, 8> blades{};  // Inphyy's legacy socket.
    // The loader verifies the weapon list and blade anchors in both pack
    // versions. Live segments already contain the projected marker pairs.
    std::vector<std::array<Blade, 2>> markers;
    std::array<mission::Name, 4> materials{};
    std::uint32_t offset{};  // Two mat4 records per strip, relative to Frame::units.
};

// A placement of the fixed scenery that can fade in front of the player. Its
// batch has a fading range, without an opaque one.
struct Veil {
    std::uint32_t instance{}, range{};  // Baked instance, and zero-based range.
    bool cells{};  // See OcclusionCone.
    Mat4 placement{};
};

// One dynamic instance range per clothing/weapon variant. All submeshes of
// that variant share the range, including their shadow pass.
struct Wardrobe {
    std::vector<std::vector<std::uint32_t>> pieces;  // [piece][variant] -> zero-based range
    // Keep the original set (A or unsuffixed) if the live SKIN is absent.
    // Zero uses all choices, including those of older scene formats.
    std::array<std::uint8_t, 32> defaults{};
    std::array<std::uint32_t, 32> cloth{};  // Optional one-based physical range per piece.
};
using Spread = std::array<std::uint8_t, 32>;

// Heights of the terrain vertices, on which the game lays its marks.
struct Ground {
    static constexpr float step = 200.f;
    std::uint32_t width{}, height{};  // Cells.
    std::vector<float> heights;       // Rows of width + 1 vertices along X. Empty if they are no such grid.
    float vertex(std::uint32_t x, std::uint32_t z) const { return heights[std::size_t{z} * (width + 1) + x]; }
    float at(float x, float z) const;  // On the drawn triangle, clamped to the map.
};

struct Scene {
    mission::Profile profile;  // Zero key for the original standalone scene.
    // The light and fog of VF_IN, which the standalone scene does not store.
    Vec4 direct{.898f, .898f, .898f, 0}, ambient{1.2f, 1.2f, 1.2f, 0};
    Vec4 specular{.898f, .898f, .898f, 1};
    Vec4 fog{.282f, .388f, .518f, 0};
    Vec4 fog_depth{60000.f, 1.f / 59900.f, 0, 0};  // Far distance, reciprocal of (far - near).
    std::array<float, 2> baked_scale{};  // World XZ to the light map of the terrain.
    Ground ground;
    std::vector<Image> images;
    bool particle_pack{};
    std::array<std::uint32_t, 2> environment_cubes{};  // Zero-based, populated after the scene has loaded.
    // WAVES and TYWAVE distort the two blurs and NOISE breaks up the vignette.
    // Flat grey in place of those that an older particle pack lacks.
    std::array<std::uint32_t, 3> screen_textures{};
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;  // Global indices, vertexOffset is always 0.
    std::vector<Mat4> instances;         // Grass uses the first three vec4s as billboard data.
    std::vector<Batch> batches;
    Vec4 origin, sun;
    std::uint32_t sample_rate{}, bone_count{};
    std::vector<Rig> rigs;
    std::vector<Soldier> soldiers;
    std::uint32_t unit_matrices{};
    std::uint32_t instance_capacity{};
    std::vector<Wardrobe> wardrobes;  // Same order as profile.types.
    std::vector<std::vector<Spread>> spreads;  // Authored [group][slot] choices.
    std::uint32_t crowd_count{};
    // Range in the alpha pass of each unit range, one based like Batch, or zero.
    std::vector<std::uint32_t> fades;
    std::vector<Veil> veils;  // Ascending by instance.
    std::array<std::uint32_t, 2> spark_points{};  // First vertex and count of the wind orb's cloud.
    Trail trail{};
};

inline constexpr std::size_t max_bones = 2048;
inline constexpr unsigned light_grid_size = 16;
inline constexpr unsigned max_lights = 400;
// At most two point lights in each record and an optional XZ index.
// Storage is reserved once, but only active records cross to the GPU.
inline constexpr unsigned light_records = (max_lights + 1) / 2 + 1 + light_grid_size * light_grid_size;
inline constexpr unsigned max_quads = mission::EmitterBatch::capacity;
inline constexpr unsigned max_weather_instances = mission::WeatherBatch::capacity / 3;
// Records of extra_draws.h, in matrices.
inline constexpr unsigned max_mark_cells = 8192;  // Terrain cells under rings and lights.
inline constexpr unsigned max_ribbon_sections = 16384;
inline constexpr std::string_view spark_skin = "ORBSPARKCLOUD.SKIN", spark_texture = "CLOUDPOINTSPRITE";
inline constexpr unsigned spark_joints = mission::SparkCloud::kJoints;
inline constexpr unsigned extra_records = max_mark_cells + max_ribbon_sections / 2 +
    mission::SpriteBatch::kPoints / 4 + (mission::LightShafts::kShafts + mission::LightShafts::kRays + 1) / 2 + 6 +
    mission::Liquids::kPoints / 4 + mission::Liquids::kLiquids;
inline bool has_weather(const Scene& scene) {
    if (!scene.particle_pack) return false;
    for (const auto& texture : scene.profile.particles.textures) {
        const auto name = mission::name_of(texture.name);
        if (name == "SNOWSTORM" || name == "RAINS" || name == "CLOUD_T2(2)") return true;
    }
    return false;
}
inline std::uint32_t frame_capacity(const Scene& scene) {
    return scene.unit_matrices + (scene.profile.key ? light_records : 0) +
           (scene.particle_pack ? 2 * max_quads : 0) +
           (scene.profile.key && scene.particle_pack ? extra_records : 0) +
           (has_weather(scene) ? 2 * max_weather_instances : 0) +
           (scene.profile.particles.meshes.empty() ? 0 : 2 * mission::kMaxEffectInstances);
}
struct alignas(16) FrameData {
    Mat4 camera, light;
    // right.w is the extra grass range (scale - 1), up.w the material mip bias.
    Vec4 eye_time, right, up, sun, direct, ambient, fog, fog_depth, specular;
    std::array<std::uint32_t, 4> lighting{};
    std::array<std::uint32_t, 4> particles{};  // Base/count of billboard pairs, then rigid pairs.
    std::array<std::uint32_t, 4> meta{};  // x: extra matrices, y: strip base, z: strips, w: weapon
    std::array<Mat4, max_bones> bones;
};
static_assert(sizeof(FrameData) == 320 + max_bones * 64);

struct InstanceRange {
    std::uint32_t first{}, count{};
    std::uint32_t shadowless{};  // Trailing instances that the shadow pass leaves out.
};

using ParticleBlend = mission::EmitterBlend;

struct ParticleRun {
    std::uint32_t first{}, count{}, texture{};
    ParticleBlend blend{};
    bool history{}, repeat_history{};
};

enum class EffectCull : std::uint8_t { none, clockwise, counter_clockwise };

struct WeatherRun {
    mission::WeatherKind kind{};
    std::uint32_t texture{}, base{}, count{};
    Vec4 factor{}, particle_info{};
    float threshold{};
    ParticleBlend blend{};
    EffectCull cull{};
    std::uint8_t clamp{};
    bool depth{};
};

struct EffectRun {
    std::uint32_t first{}, count{}, model{};
    ParticleBlend blend{};
    bool depth{};  // true = Z test enabled
    std::uint16_t sampling{};  // mission::mesh_sampling, without its two rejection bits.
    EffectCull cull{};
    bool opaque{};  // No blend, and depth is written when tested. These runs come first.
};

// The marks on the ground and the elements of extras.h, as extras.vert draws them.
// The two liquids of 8221C088 bend the scene. The clouds have their own list and shaders.
enum class ExtraShape : std::uint32_t { mark, ribbon, sprite, shaft, stones, blade, ripple, water, liquid, clouds };
struct ExtraPush {
    ExtraShape shape{};
    std::uint32_t base{};  // First record in FrameData::bones.
    std::array<float, 2> reserved{};
    std::array<Vec4, 4> values{};
};
struct ExtraRun {
    ExtraPush push{};
    std::uint32_t first{}, count{};  // Quads.
    std::uint32_t texture{};         // In the particle pack. The shafts bind their four.
    std::uint8_t blend{};            // In extra_blends.
    bool solid{};                    // Writes depth.
};
// Every blend that the elements may bring, in the Xenos numbers of StripBlend. The
// shafts use {0, 1, 7} over premultiplied colours. {0, 4, 1} is what the factory
// 82208F60 leaves in a class 15 ribbon: the arrows and the souls keep it.
inline constexpr std::array<mission::StripBlend, 8> extra_blends{
    {{0, 6, 7}, {0, 6, 1}, {0, 1, 1}, {0, 1, 7}, {0, 1, 0}, {4, 6, 1}, {4, 1, 1}, {0, 4, 1}}};
constexpr std::optional<std::uint8_t> extra_blend(const mission::StripBlend& blend) {
    for (std::uint8_t i = 0; i < extra_blends.size(); ++i)
        if (extra_blends[i] == blend) return i;
    return std::nullopt;
}
inline constexpr std::array<std::string_view, 4> shaft_textures{"P_FR_SS00", "P_FR_SS01", "PL_SUN_M01", "PL_SUN_M02"};
inline constexpr std::array<std::string_view, 5> flare_textures{"SUN", "FLARE1", "FLARE2", "FLARE3", "FLARE4"};
// Index in the particle pack of a name as the game writes it, with any path and extension.
std::optional<std::uint32_t> particle_texture(const Scene& scene, std::string_view name);

// Temporal ownership of the material source, separate from the pose clock.
struct HistoryKey {
    std::uint64_t visit{}, camera{}, update_ns{};
    std::uint32_t serial{};
    bool operator==(const HistoryKey&) const = default;
};

// The points of one cloud, over its own vertices. 8221F558 grows them near the end.
struct SparkRun {
    std::uint32_t base{};  // Root of the points in FrameData::bones, then the solid one and its palette.
    float size{}, opacity{};  // Pixels of a 720 line image at a distance of one.
    float fill{};  // Estimated square pixels of all its points at 720 lines.
};

struct Frame : FrameData {
    bool draw_player{true};  // CPU visibility only. FrameData remains the shader ABI.
    HistoryKey history{};
    mission::Screen screen{};  // Already interpolated. The default leaves the scene untouched.
    // Steps of 25 ms shown since the one that `screen` took its ticks from. Tick
    // plus age is the clock of the screen passes, continuous across steps.
    float step_age{};
    std::span<const EffectRun> effects_drawn{};
    std::array<WeatherRun, mission::WeatherBatch::limit> weather{};
    std::uint32_t weather_count{};
    std::span<const ParticleRun> particles_drawn{};
    std::span<const ExtraRun> marks_drawn{}, extras_drawn{};  // The ripples come first.
    std::span<const SparkRun> sparks_drawn{};  // Under the particles and all of the above.
    std::uint32_t flare{};  // Records of the lens flare in FrameData::bones, or zero.
    std::span<const Mat4> units{};
    std::span<const Mat4> placements{};
    std::span<const InstanceRange> ranges{};
    // Baked instances drawn by a fading range instead, ascending. They keep
    // their shadow and their reflection.
    std::span<const std::uint32_t> veiled{};
};

Scene load_scene(const std::filesystem::path& path, bool live = false);
// Reads only the signature. False when another version prepared the file.
bool campaign_scene(const std::filesystem::path& path);

}  // namespace n3::vk_scene

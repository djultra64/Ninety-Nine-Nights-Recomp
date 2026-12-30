#pragma once

// Draw-bank observations, copied between the game and Vulkan.
#include "mission_screen_history.h"
#include <algorithm>
#include <array>
#include <cstdint>

namespace n3::mission {

struct EmitterBank {
    std::uint32_t engine{}, index{}, serial{};
    bool operator==(const EmitterBank&) const = default;
};

struct EmitterTag {
    EmitterBank bank{};
    std::uint64_t map{}, camera{}, update_ns{};
    std::uint32_t generation{};
    bool operator==(const EmitterTag&) const = default;
};

enum class EmitterMaterial : std::uint16_t {
    attack_glow_t2, attack_d001, fireworks_t001, glow, hitcr_2n, hitcr_5n,
    cloud_018, cloud_017, grasswalk1_n, dust4, dust6, cloud_007, slash_lightud,
    spark, slash_light2ud2, cloud_001, hitcr_4n, hitcr_3n, hitround
};

// Shared by the live texture bindings and the portable scene reader.
struct ParticleShape { std::uint16_t side, format; };
inline constexpr std::array<ParticleShape, 19> kParticleAtlas{{
    {256, 20}, {128, 20}, {64, 20}, {32, 18}, {256, 20}, {32, 19}, {256, 20},
    {128, 20}, {128, 20}, {128, 20}, {256, 20}, {256, 20}, {256, 20}, {128, 19},
    {256, 20}, {256, 20}, {512, 18}, {32, 20}, {256, 20}
}};

static_assert(kParticleAtlas.size() == static_cast<unsigned>(EmitterMaterial::hitround) + 1);

inline constexpr std::uint16_t kNoEmitterFade = 0xffff;
struct EmitterDepthFade {
    std::array<float, 3> anchor{};
    float near_z{}, far_z{}, base_alpha{};
};

struct EmitterQuad {
    std::array<float, 3> center{};
    std::array<float, 4> rgba{};
    float size{}, phase{}, duration{};
    std::array<float, 2> right{}, up{};  // Half-axes in the view plane.
    std::uint32_t emitter_id{};
    std::uint16_t child{}, element{};
    EmitterMaterial material{};
    std::uint16_t raster_index{}, depth_fade{kNoEmitterFade};
    float curve_alpha{}, volume_z{};
};

static_assert(sizeof(EmitterQuad) <= 80);

enum class EmitterStatus : std::uint8_t {
    no_bank, no_tag, no_pass, camera, target, descriptor, multiple_passes,
    bank_changed, overflow, incomplete, complete
};

struct EmitterRaster {
    std::uint32_t depth{}, blend{}, color_control{}, color_mask{}, alpha_ref{}, polygon{}, mode{}, query{};
    std::array<std::uint32_t, 6> texture_fetch{};
    bool operator==(const EmitterRaster&) const = default;
};

enum class EmitterBlend : std::uint8_t {
    alpha, add_scaled, add,
    reverse_one, reverse_scaled, reverse_darken, reverse_attenuated, max_scaled,
    unsupported
};

inline constexpr unsigned kFirstExtendedBlend = static_cast<unsigned>(EmitterBlend::reverse_one);
inline constexpr unsigned kExtendedBlendCount =
    static_cast<unsigned>(EmitterBlend::unsupported) - kFirstExtendedBlend;

namespace detail {

struct EmitterBlendRule {
    std::uint32_t operation, source, destination;
    std::uint32_t word, mask;
    EmitterBlend blend;
};

inline constexpr std::uint32_t kBlendRgbFields = 0x00001FFFu;
inline constexpr std::uint32_t kBlendRgbaFields = 0x1FFF1FFFu;

// BPF operation/factors and the shadow RB_BLENDCONTROL0 word at submission.
inline constexpr EmitterBlendRule kEmitterBlendRules[] = {
    {0, 4, 1, 0x00000106u, kBlendRgbFields,  EmitterBlend::add_scaled},
    {0, 4, 5, 0x00000706u, kBlendRgbFields,  EmitterBlend::alpha},
    {0, 1, 1, 0x01010101u, 0xFFFFFFFFu,      EmitterBlend::add},
    {2, 1, 1, 0x01810181u, kBlendRgbaFields, EmitterBlend::reverse_one},
    {2, 4, 1, 0x01860186u, kBlendRgbaFields, EmitterBlend::reverse_scaled},
    {2, 0, 5, 0x07800780u, kBlendRgbaFields, EmitterBlend::reverse_darken},
    {2, 4, 5, 0x07860786u, kBlendRgbaFields, EmitterBlend::reverse_attenuated},
    {4, 4, 1, 0x01660166u, kBlendRgbaFields, EmitterBlend::max_scaled},
};

}  // namespace detail

constexpr EmitterBlend DescribeEmitterBlend(std::uint32_t operation, std::uint32_t source,
                                             std::uint32_t destination) noexcept {
    for (const auto& rule : detail::kEmitterBlendRules) {
        if (rule.operation == operation && rule.source == source && rule.destination == destination)
            return rule.blend;
    }
    return EmitterBlend::unsupported;
}

constexpr EmitterBlend ClassifyEmitterBlend(const EmitterRaster& raster) noexcept {
    for (const auto& rule : detail::kEmitterBlendRules) {
        if ((raster.blend & rule.mask) == rule.word) {
            if (rule.blend >= EmitterBlend::reverse_one && (raster.color_mask & 0xFu) != 0xFu)
                return EmitterBlend::unsupported;
            return rule.blend;
        }
    }
    return EmitterBlend::unsupported;
}

constexpr bool WeatherBlend(EmitterBlend blend) noexcept {
    return blend <= EmitterBlend::add || blend == EmitterBlend::reverse_attenuated;
}

// FXMeshFlat.fx declares neither sampler nor render states. The blend comes
// from the element. All 9,719 BFX elements use one of the first three words
// (operation 0 or 4, SRC_ALPHA with ONE or INV_SRC_ALPHA).
constexpr EmitterBlend ClassifyMeshBlend(std::uint32_t word) noexcept {
    switch (word) {
        case 0x07060706u: return EmitterBlend::alpha;
        case 0x01060106u: return EmitterBlend::add_scaled;
        case 0x01860186u: return EmitterBlend::reverse_scaled;
        case 0x01010101u: return EmitterBlend::add;
        default: return EmitterBlend::unsupported;
    }
}

// 8239CC60 writes ONE and ZERO when blending is disabled.
inline constexpr std::uint32_t kBlendDisabled = 0x00010001u;

// A Xenos depth word of a rigid effect: no test, or the compare of either
// projection. The first world list also writes depth, the second one never does.
constexpr bool MeshDepth(std::uint32_t word, bool opaque) noexcept {
    if (word & 1u) return false;
    if (!(word & 2u)) return opaque || !(word & 4u);
    const auto compare = word & 0x77u, write = opaque ? 4u : 0u;
    return compare == (0x32u | write) || compare == (0x62u | write);
}

// The sampler is whatever the previous draw left in the texture fetch.
// The low byte is also the set of push flags read by scene.frag. A mirrored
// axis folds in the shader and then clamps, which gives the same texels.
namespace mesh_sampling {
inline constexpr std::uint16_t base_level = 1, clamp_u = 2, clamp_v = 4, nearest_mip = 8,
                               nearest = 16, anisotropic = 32, mirror_u = 64, mirror_v = 128,
                               bad_address = 256, bad_filter = 512;

constexpr std::uint16_t Classify(const std::array<std::uint32_t, 6>& f) noexcept {
    const auto u = (f[0] >> 10) & 7u, v = (f[0] >> 13) & 7u;
    const auto mag = (f[3] >> 19) & 3u, min = (f[3] >> 21) & 3u, mip = (f[3] >> 23) & 3u;
    const auto ratio = (f[3] >> 25) & 7u;
    std::uint16_t out = 0;
    if (u > 2 || v > 2) out |= bad_address;
    if (u) out |= u == 1 ? clamp_u | mirror_u : clamp_u;
    if (v) out |= v == 1 ? clamp_v | mirror_v : clamp_v;
    if (mip > 2 || ratio > 5 || mag > 1 || min > 1) out |= bad_filter;
    if (mip == 2 || !(f[4] & 0x3C0u)) out |= base_level;
    if (ratio > 1) {
        // Anisotropy replaces the minification and magnification filters.
        out |= anisotropic;
    } else {
        if (mag != min) out |= bad_filter;
        if (!mag) out |= nearest;
        if (!mip) out |= nearest_mip;
    }
    return out;
}
}  // namespace mesh_sampling

struct EmitterMaterialState {
    EmitterMaterial material{};
    EmitterRaster raster{};
    std::array<std::array<float, 2>, 4> uv{};
    bool history{}, repeat_history{};
    bool operator==(const EmitterMaterialState&) const = default;
};

enum class EmitterFault : std::uint8_t {
    none, identity, raster, bindings, technique, parameters, camera_target,
    range, buffers, duplicate, capacity
};

// All reasons in an observed bank, including failures before an indexed draw.
// No guest pointers or contents of constants are exported to the trace.
enum class Reject : std::uint8_t {
    source, unknown, name, identity, drawable, child_slot, selector, child,
    operation, raster, texture_fetch, shape, history, texture, binding,
    declaration, layout, streams, stride, effect, technique, programs, signature,
    target, viewport, matrices, constants, curve, palette, corners, prepare,
    vertex_buffer, index_buffer, vertices, evaluate, store, fade_inputs, fade_origin, fade_alpha,
    volume_phase, descriptor_count, selector_read, selector_mismatch, element_count,
    cpu_range, cpu_device, cpu_begin, depth_mapping, indices, vertex_layout, projection, basis, corners_xy,
    lifetime, origin, placement, dimensions, color, vertex_copy, index_copy
};

static_assert(static_cast<unsigned>(Reject::index_copy) < 64);

struct EmitterPrepare44Diagnostics {
    std::uint32_t prepared{}, normalized{};
    std::uint32_t projection{}, view_mismatch{}, view_xyz{}, view_w{}, determinant{}, other{};
};

// Draws from the last world sweep, in submission order. The reader owns
// its vertices only until the bank closes. Never forward a guest address.
enum class WeatherKind : std::uint32_t { rain, snow, fog };

struct WeatherVertex {
    float x{}, y{}, z{}, u{}, v{}, dx{}, dy{};
};

struct WeatherDraw {
    WeatherKind kind{};
    std::uint32_t texture{}, first{}, count{};
    std::array<float, 4> factor{1.f, 1.f, 1.f, 1.f};
    std::array<float, 4> particle_info{};
    float threshold{-1.f};
    EmitterBlend blend{};
    std::uint8_t cull{}, clamp{};  // Clamp U and V in bits 0 and 1, mirror in 2 and 3.
    bool depth{};
};

struct WeatherBatch {
    // 7,998 vertices of rain, 4,000 of area fog and room for screen strips.
    static constexpr std::uint32_t limit = 4, capacity = 12016;
    std::uint32_t count{}, used{};
    std::array<WeatherDraw, limit> draws{};
    std::array<WeatherVertex, capacity> vertices{};
};

struct WeatherStats {
    std::uint32_t rain{}, snow{}, fog{}, submitted{}, rejected{}, reasons{};
    std::uint32_t vs{}, ps{}, control{}, blend{}, depth{}, sampler{}, raster{}, alpha_ref{};
    std::uint32_t entries{}, recognized{}, attributes{}, planes{}, accepted{}, drawn{};
    std::array<std::uint32_t, 3> failures{};
};

struct EmitterDiagnostics {
    std::uint64_t reject_mask{};

    bool reject(Reject reason) {
        reject_mask |= std::uint64_t{1} << static_cast<unsigned>(reason);
        return false;
    }

    std::array<std::uint32_t, 4> source_modes{};
    std::uint32_t calls{}, family{}, identity{}, child{}, indexer{}, emitted{};
    std::uint32_t bindings{}, technique{}, parameters{}, camera{}, raster{}, duplicates{}, overflow{}, excluded{};
    std::uint32_t range{}, buffers{}, dropped_ranges{}, drawn_elements{}, accepted_elements{};
    std::uint32_t quad_capacity_drops{}, material_capacity_drops{}, fade_capacity_drops{};
    std::uint32_t peak_range_quads{};
    std::uint32_t cpu_attempts{}, cpu_commits{}, cpu_elements{};
    screen_history::Diagnostics history_detail{};
    WeatherStats weather{};
    EmitterPrepare44Diagnostics prepare44{};
    std::uint32_t history_requested{}, history_committed{}, history_quads{};
    std::uint32_t history_unsupported{}, history_binding{}, history_sampler{};
    std::uint32_t blend_unknown_ranges{}, blend_state_mismatch_ranges{};
    // Slots start at reverse_one. A delivered range committed all its quads to the bank.
    std::array<std::uint32_t, kExtendedBlendCount> blend_observed_ranges{}, blend_delivered_ranges{};
    std::uint32_t entered_ages{}, drawn_ages{}, accepted_ages{};
    std::uint32_t vertex_program_bytes{}, pixel_program_bytes{}, depth_flags{};
    EmitterFault fault{};
    bool raster_read{};
    EmitterRaster raster_sample{};
};

// Rigid effects of both world lists, in their original draw order. An opacity
// of 1 (822C53B0) puts a mesh in the first list, which does not blend.
struct EffectInstance {
    std::array<float, 16> world{};
    std::array<float, 4> color{};
    std::uint32_t model{}, graphic{}, ordinal{};
    EmitterRaster raster{};
    bool opaque{};
};
inline constexpr std::uint32_t kMaxEffectInstances = 64;
struct MeshEmissions {
    std::uint32_t candidates{}, submitted{}, count{}, rejected{}, skipped{};
    std::uint32_t first_polygon{};
    std::uint64_t reasons{};
    std::uint32_t raster_seen{};
    // Blend word and fetch words 0, 3, 4 and 5 of the first rejected state,
    // or of the first draw in a bank without one.
    std::array<std::uint32_t, 5> state{};
    bool state_seen{}, state_rejected{};
    std::array<EffectInstance, kMaxEffectInstances> list{};
};

struct EmitterBatch {
    static constexpr std::uint32_t capacity = 16384;
    static constexpr std::uint32_t material_capacity = 512;
    static constexpr std::uint32_t fade_capacity = 1024;
    static_assert(material_capacity <= UINT16_MAX && fade_capacity <= kNoEmitterFade);

    EmitterTag tag{};
    EmitterStatus status{EmitterStatus::no_bank};
    std::uint32_t count{};
    std::uint16_t material_count{}, fade_count{};
    EmitterDiagnostics diagnostics{};
    std::array<EmitterMaterialState, material_capacity> materials{};
    std::array<EmitterDepthFade, fade_capacity> fades{};
    std::array<EmitterQuad, capacity> quads{};
    MeshEmissions meshes{};
    WeatherBatch weather{};

    // D reuses one bank. The producer fills every field of each new record
    // before raising its count. Consumers never read outside those prefixes.
    void reset() noexcept {
        tag = {};
        status = EmitterStatus::no_bank;
        count = material_count = fade_count = 0;
        diagnostics = {};
        meshes.candidates = meshes.submitted = meshes.count = 0;
        meshes.rejected = meshes.skipped = 0;
        meshes.reasons = 0;
        meshes.first_polygon = meshes.raster_seen = 0;
        meshes.state = {};
        meshes.state_seen = meshes.state_rejected = false;
        weather.count = weather.used = 0;
    }

    void copy_used(const EmitterBatch& src) noexcept {
        reset();
        if (src.count > quads.size() || src.fade_count > fades.size() ||
            src.material_count > materials.size() || src.meshes.count > meshes.list.size() ||
            src.weather.count > weather.draws.size() || src.weather.used > weather.vertices.size()) return;
        tag = src.tag;
        status = src.status;
        diagnostics = src.diagnostics;
        count = src.count;
        material_count = src.material_count;
        fade_count = src.fade_count;
        std::copy_n(src.materials.begin(), material_count, materials.begin());
        std::copy_n(src.fades.begin(), fade_count, fades.begin());
        std::copy_n(src.quads.begin(), count, quads.begin());
        meshes.candidates = src.meshes.candidates;
        meshes.submitted = src.meshes.submitted;
        meshes.count = src.meshes.count;
        meshes.rejected = src.meshes.rejected;
        meshes.skipped = src.meshes.skipped;
        meshes.reasons = src.meshes.reasons;
        meshes.first_polygon = src.meshes.first_polygon;
        meshes.raster_seen = src.meshes.raster_seen;
        meshes.state = src.meshes.state;
        meshes.state_seen = src.meshes.state_seen;
        meshes.state_rejected = src.meshes.state_rejected;
        std::copy_n(src.meshes.list.begin(), meshes.count, meshes.list.begin());
        weather.count = src.weather.count;
        weather.used = src.weather.used;
        std::copy_n(src.weather.draws.begin(), weather.count, weather.draws.begin());
        std::copy_n(src.weather.vertices.begin(), weather.used, weather.vertices.begin());
    }
};

}  // namespace n3::mission

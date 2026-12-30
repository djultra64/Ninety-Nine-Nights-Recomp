#pragma once

// The late world sweep submits three kinds of geometry outside the BPF pass.
// Keep them local to the draw thread until that exact sweep has closed.
// Authored by djultra64.
#include "mission_emitter.h"

namespace n3::mission::weather {

enum class Fault : std::uint32_t {
    camera = 1, owner = 2, texture = 4, reserve = 8, geometry = 16, program = 32,
    state = 64, order = 128, capacity = 256, bank = 512, binding = 1024,
    lifetime = 2048, object = 4096, factor = 8192, sampler = 16384, sweep = 32768,
    effect = 65536, viewport = 131072, projection = 262144, material_name = 524288
};

constexpr unsigned index(WeatherKind kind) { return static_cast<unsigned>(kind); }
constexpr unsigned bit(WeatherKind kind) { return 1u << index(kind); }

struct Context {
    EmitterBatch& batch;
    const ParticleCatalog& catalog;
    std::uint32_t device{}, host{}, camera{}, target{}, object{};
    std::uint32_t depth{}, width{}, height{};
    WeatherKind kind{};

    bool reject(Fault fault) const {
        auto& d = batch.diagnostics.weather;
        ++d.rejected;
        d.reasons |= static_cast<std::uint32_t>(fault);
        d.failures[index(kind)] |= static_cast<std::uint32_t>(fault);
        return false;
    }

    bool room(std::uint32_t n) const {
        const auto& out = batch.weather;
        return n && out.count < out.draws.size() && out.used <= out.vertices.size() &&
               n <= out.vertices.size() - out.used;
    }

    void commit(const WeatherDraw& draw) {
        auto& out = batch.weather;
        if (draw.kind != kind || draw.first != out.used || !room(draw.count)) {
            reject(Fault::order);
            return;
        }
        out.draws[out.count++] = draw;
        out.used += draw.count;
        auto& d = batch.diagnostics.weather;
        d.accepted |= bit(kind);
        ++d.submitted;
    }
};

// Effect table entry, selected technique, first pass, and both live program
// objects must agree. Code lengths alone cannot identify a program.
struct Profile {
    std::string_view texture, effect;
    std::uint32_t width, height, effect_offset, vs, ps;
};

inline constexpr std::array profiles{
    Profile{"RAINS", "TEXTURENOLIGHTING.FX", 64, 64, 32, 120, 48},
    Profile{"SNOWSTORM", "2DFSEFFECT.FX", 1024, 512, 20, 168, 60},
    Profile{"CLOUD_T2(2)", "ENVIRONMENTFOG.FX", 512, 512, 152, 360, 48},
};

template <class Memory>
bool programs(Context& ctx, const Memory& read, const Profile& profile) {
    const auto engine = std::uint64_t{ctx.batch.tag.bank.engine};
    const auto d = std::uint64_t{ctx.device};
    std::uint32_t id, entry, effect, value, table, technique, list, pass;
    if (!read.Word(std::uint64_t{ctx.object} + profile.effect_offset, id) || id >= 1000 ||
        !read.Word(engine + 4 * (7542 + id), entry) || !entry ||
        !detail::Named(read, std::uint64_t{entry} + 4, profile.effect) ||
        !read.Word(std::uint64_t{entry} + 260, effect) || !effect)
        return ctx.reject(Fault::effect);
    const auto q = std::uint64_t{effect};
    if (!read.Word(q + 700, value) || value != d ||
        !read.Word(q + 520, value) || value != 0x0003FFFC ||
        !read.Word(q + 512, table) || !table || !read.Word(table, technique) || !technique ||
        !read.Word(q + 516, value) || value != technique ||
        !read.Word(std::uint64_t{technique} + 12, list) || !list ||
        !read.Word(std::uint64_t{list} + 8, pass) || !pass)
        return ctx.reject(Fault::program);
    auto& stats = ctx.batch.diagnostics.weather;
    for (const bool vertex : {true, false}) {
        std::uint32_t reference, object;
        auto& size = vertex ? stats.vs : stats.ps;
        if (!read.Word(std::uint64_t{pass} + (vertex ? 72 : 76), reference) || !reference ||
            !read.Word(reference, object) || !object ||
            !read.Word(d + (vertex ? 12948 : 12944), value) || value != object ||
            !read.Word(std::uint64_t{object} + (vertex ? 600 : 60), size))
            return ctx.reject(Fault::program);
    }
    return (stats.vs == profile.vs && stats.ps == profile.ps) || ctx.reject(Fault::program);
}

template <class Memory>
bool surface(Context& ctx, const Memory& read) {
    const auto engine = std::uint64_t{ctx.batch.tag.bank.engine};
    const auto d = std::uint64_t{ctx.device};
    EmitterBank bank;
    std::uint32_t value;
    if (!emitter::ReadBank(read, ctx.batch.tag.bank.engine, bank) || bank != ctx.batch.tag.bank)
        return ctx.reject(Fault::bank);
    if (!read.Word(engine + 22156, value) || value != ctx.host ||
        !read.Word(std::uint64_t{ctx.host} + 16, value) || value != d ||
        !read.Word(engine + 20424, value) || value != ctx.camera ||
        !read.Word(d + 12536, value) || value != ctx.target ||
        !read.Word(d + 12552, value) || value != ctx.depth)
        return ctx.reject(Fault::camera);
    if (!read.Word(d + 12808, value) || value || !read.Word(d + 12812, value) || value ||
        !read.Word(d + 12816, value) || value != ctx.width ||
        !read.Word(d + 12820, value) || value != ctx.height ||
        !read.Word(d + 11524, value) || (value & 0x7FFF7FFFu) ||
        !read.Word(d + 11528, value) || (value & 0x7FFF7FFFu) != (ctx.width | (ctx.height << 16)))
        return ctx.reject(Fault::viewport);
    return true;
}

template <class Memory>
bool texture(Context& ctx, const Memory& read, const Profile& profile, std::uint32_t id,
             WeatherDraw& out) {
    const auto engine = std::uint64_t{ctx.batch.tag.bank.engine};
    std::uint32_t image, resource, bound, ptr;
    if (id >= 2048 || !read.Word(engine + 4 * (8942 + id), image) || !image ||
        !read.Word(std::uint64_t{image} + 12, resource) || !resource ||
        !read.Word(std::uint64_t{ctx.device} + 12704, bound) || bound != resource)
        return ctx.reject(Fault::texture);
    Name file{};
    if (!read.Word(std::uint64_t{image} + 8, ptr) || !detail::ReadAssetName(read, ptr, file))
        return ctx.reject(Fault::material_name);
    auto stem = name_of(file);
    if (stem.ends_with(".DDS") || stem.ends_with(".36T")) stem.remove_suffix(4);
    if (stem != profile.texture) return ctx.reject(Fault::material_name);
    for (const auto& t : ctx.catalog.textures) {
        if (name_of(t.name) != stem) continue;
        if (t.volume || t.format != 20 || t.width != profile.width || t.height != profile.height)
            return ctx.reject(Fault::texture);
        out.texture = static_cast<std::uint32_t>(&t - ctx.catalog.textures.data());
        return true;
    }
    return ctx.reject(Fault::texture);
}

template <class Memory>
bool material(Context& ctx, const Memory& read, WeatherKind kind, std::uint32_t texture_id,
              WeatherDraw& out) {
    if (kind != ctx.kind || index(kind) >= profiles.size()) return ctx.reject(Fault::object);
    const auto d = std::uint64_t{ctx.device};
    const auto& profile = profiles[index(kind)];
    if (!surface(ctx, read)) return false;
    EmitterRaster r;
    if (!emitter::ReadRaster(read, d, r)) return ctx.reject(Fault::state);
    auto& stats = ctx.batch.diagnostics.weather;
    const auto& f = r.texture_fetch;
    stats.control = r.color_control;
    stats.blend = r.blend;
    stats.depth = r.depth;
    stats.raster = r.polygon;
    stats.alpha_ref = r.alpha_ref;
    stats.sampler = ((f[0] >> 10) & 63u) | (((f[3] >> 19) & 511u) << 6) |
                    (((f[4] >> 2) & 255u) << 15);
    stats.attributes = (f[1] & 0xfffu) | ((f[3] & 0x7ffffu) << 12);
    stats.planes = f[2];
    if (!programs(ctx, read, profile) || !texture(ctx, read, profile, texture_id, out)) return false;

    // Single-level tiled BC3. U and V may independently repeat, mirror or clamp.
    // Rain inherits this state from the previous draw.
    const auto u = (f[0] >> 10) & 7u, v = (f[0] >> 13) & 7u;
    const auto pitch = ((f[0] >> 22) & 0x1FFu) * 32;
    if ((f[0] & 0x800003FFu) != 0x80000002u || pitch != std::max(profile.width, 128u) ||
        (f[1] & 0x4FFu) != 0x54u || f[2] != ((profile.width - 1) | ((profile.height - 1) << 13)) ||
        ((f[5] >> 9) & 3u) != 1u || (f[3] & 0x7FFFFu) != (0x688u << 1) ||
        u > 2 || v > 2 || ((f[3] >> 19) & 15u) != 5u ||
        ((f[3] >> 25) & 7u) > 5u || (f[4] & 0x3FCu) || (f[5] & 0x4u))
        return ctx.reject(Fault::sampler);
    out.clamp = (u ? 1u : 0u) | (v ? 2u : 0u) | (u == 1 ? 4u : 0u) | (v == 1 ? 8u : 0u);

    const auto cull = r.polygon & 3u, fill = (r.polygon >> 3) & 3u;
    std::uint32_t offset, transform;
    // Rain sets the two factors and inherits the operation of the last effect.
    const auto blend = ClassifyEmitterBlend(r);
    if ((r.mode & 7u) != 4 || r.query || (r.polygon & 0x00103800u) ||
        fill == 1 || fill == 3 || cull == 3 ||
        ((r.polygon & (1u << 16)) && (!read.Word(d + 11520, offset) || (offset & 0x7FFF7FFFu))) ||
        (r.depth & 5u) || (r.color_mask & 0xFFFFu) != 15u || (r.color_control & 16u) ||
        !WeatherBlend(blend) || !read.Word(d + 11660, transform) || (transform & 0x70Fu) != 0x40Fu)
        return ctx.reject(Fault::state);
    if ((r.color_control & 8u) && (r.color_control & 7u) != 7u) {
        const float ref = std::bit_cast<float>(r.alpha_ref);
        if ((r.color_control & 7u) != 6u || !(ref >= 0.f && ref <= 1.f)) return ctx.reject(Fault::state);
        out.threshold = ref;
    }
    out.blend = blend;
    out.depth = (r.depth & 2u) && ((r.depth >> 4) & 7u) != 7u;
    if (out.depth || cull) {
        float sx, sy;
        if (!detail::ReadFloat(read, d + 11592, sx) || sx <= 0.f ||
            !detail::ReadFloat(read, d + 11600, sy) || sy >= 0.f)
            return ctx.reject(Fault::viewport);
        if (out.depth) {
            std::array<float, 16> p;
            float scale = 1.f;
            if (!emitter::ReadFloats(read, std::uint64_t{ctx.camera} + 372, p) ||
                p[2] || p[6] || !(p[11] > 0.f) || p[15] ||
                ((transform & 0x10u) && !detail::ReadFloat(read, d + 11608, scale)))
                return ctx.reject(Fault::projection);
            const double slope = scale * (double(p[10]) * p[15] - double(p[11]) * p[14]);
            const auto z = r.depth & 0x77u;
            if (!((z == 0x32u && slope > 0) || (z == 0x62u && slope < 0)))
                return ctx.reject(Fault::projection);
        }
        out.cull = !cull ? 0u : ((cull == 1) == bool(r.polygon & 4u) ? 1u : 2u);
    }
    return true;
}

}  // namespace n3::mission::weather

#include "mission_fog.h"
#include "mission_rain.h"
#include "mission_snow.h"

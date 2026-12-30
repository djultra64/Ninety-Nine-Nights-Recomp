#pragma once

// Authored by djultra64. Included by mission_weather.h.
namespace n3::mission::weather::snow {

inline constexpr std::uint64_t kMission = 0x82B59050;
inline constexpr std::uint64_t kEffectManager = 0x82B476E4;
inline constexpr std::uint32_t kClass22 = 0x8204F924;
inline constexpr std::uint32_t kTriangleStrip = 6;
inline constexpr std::uint32_t kVertices = 4;
inline constexpr std::uint32_t kStride = 16;
inline constexpr std::uint32_t kAtlasSide = 4;

struct Origin {
    std::uint32_t manager{}, handle{}, object{}, texture{}, tick{};
    bool operator==(const Origin&) const = default;
};

inline bool HasBlizzard(MapKey map) {
    return map == map_key("VZ_MY0") || map == map_key("VZ_MY") ||
           map == map_key("VZ_AS2") || map == map_key("VZ_DW") ||
           map == map_key("VZ_DW2");
}

template <class Memory>
bool FindOrigin(const Memory& read, std::uint32_t object, Origin& out) {
    std::uint32_t manager, handle, texture;
    if (!object ||
        !read.Word(kMission + 4836, handle) || handle > 0x7FFFFFFFu ||
        !read.Word(kMission + 4840, texture) || texture > 0x7FFFFFFFu ||
        !read.Word(kEffectManager, manager) || !manager) return false;

    const auto effects = std::uint64_t{manager};
    const auto effect = std::uint64_t{object};
    std::uint32_t slots, count, live_object, vtable, tick;
    if (!read.Word(effects + 136, count) || count > 1000 || handle >= count ||
        !read.Word(effects + 4, slots) || !slots ||
        !read.Word(std::uint64_t{slots} + 4ull * handle, live_object) ||
        live_object != object ||
        !read.Word(effect, vtable) || vtable != kClass22 ||
        !read.Word(effect + 32, tick)) return false;

    out = {manager, handle, object, texture, tick};
    return true;
}

struct Capture {
    Context& ctx;
    Origin origin{};
    bool attempted{};

    // Entry to 822117E8, with ctx.object set to its original r3.
    template <class Memory>
    bool open(const Memory& read) {
        return HasBlizzard(ctx.batch.tag.map) && FindOrigin(read, ctx.object, origin);
    }

    // Entry to 823A6A10 at the known site, before it flushes device state.
    template <class Memory>
    bool draw(const Memory& read, std::uint32_t device, std::uint32_t primitive,
              std::uint32_t first, std::uint32_t count) {
        if (!origin.object || attempted) return false;
        attempted = true;
        ++ctx.batch.diagnostics.weather.snow;

        const auto reject = [this](Fault fault) {
            ctx.reject(fault);
            return false;
        };

        Origin current;
        if (!FindOrigin(read, ctx.object, current) || current != origin)
            return reject(Fault::lifetime);

        const auto effect = std::uint64_t{origin.object};
        std::uint32_t active, life, technique, grid, interval, texture, alpha;
        std::uint8_t variant;
        if (!read.Word(effect + 8, active) || active != 1 ||
            !read.Word(effect + 12, life) || life != 2 ||
            !read.Word(effect + 56, technique) || technique != 0 ||
            !read.Byte(effect + 60, variant) || variant != 1)
            return reject(Fault::object);
        if (!read.Word(effect + 24, texture) || texture != origin.texture)
            return reject(Fault::texture);
        if (!read.Word(effect + 40, grid) || grid != kAtlasSide ||
            !read.Word(effect + 44, interval) || interval != 1 ||
            !read.Word(effect + 36, alpha) ||
            (alpha != std::bit_cast<std::uint32_t>(40.f * 0.01f) &&
             alpha != std::bit_cast<std::uint32_t>(80.f * 0.01f)))
            return reject(Fault::factor);

        if (primitive != kTriangleStrip || first != 0 || count != kVertices)
            return reject(Fault::geometry);
        if (!device || device != ctx.device) return reject(Fault::binding);
        const auto dev = std::uint64_t{device};
        std::uint32_t buffer, bound_buffer, offset;
        std::uint8_t stride_words;
        if (!read.Word(effect + 16, buffer) || !buffer ||
            !read.Word(dev + 12556, offset) || offset != 0 ||
            !read.Word(dev + 12560, bound_buffer) || bound_buffer != buffer ||
            !read.Byte(dev + 12688, stride_words) || stride_words != kStride / 4)
            return reject(Fault::binding);

        std::array<float, 4> vfactor;
        std::uint32_t ps_alpha;
        if (!emitter::ReadFloats(read, dev + emitter::kVertexConstants, vfactor) ||
            !read.Word(dev + 6016 + 4, ps_alpha) || ps_alpha != alpha ||
            !(vfactor[0] >= 0.f && vfactor[0] < float(kAtlasSide * kAtlasSide)) ||
            vfactor[2] != float(kAtlasSide) || vfactor[3] != 1.f / float(kAtlasSide))
            return reject(Fault::factor);

        const auto tile = static_cast<std::uint32_t>(vfactor[0]);
        if (float(tile) != vfactor[0]) return reject(Fault::factor);

        std::uint64_t address;
        std::array<float, kVertices * 4> raw;
        if (!emitter::BufferSpan(read, buffer, 0, kVertices * kStride, false, address) ||
            !emitter::ReadFloats(read, address, raw))
            return reject(Fault::geometry);

        const float column = float(tile % kAtlasSide);
        const float row = float(tile / kAtlasSide);
        std::array<WeatherVertex, kVertices> vertices;
        for (std::uint32_t i = 0; i < kVertices; ++i) {
            const float u = float(i & 1u);
            const float v = float(i >> 1);
            const auto j = 4 * i;
            if (raw[j] != 2.f * u - 1.f || raw[j + 1] != 1.f - 2.f * v ||
                raw[j + 2] != u || raw[j + 3] != v)
                return reject(Fault::geometry);
            // The Sprite VS passes through clip XY and places the input UV
            // in one tile of the atlas. The destination keeps strip order.
            vertices[i] = {raw[j], raw[j + 1], 0.f,
                           (column + raw[j + 2]) * vfactor[3],
                           (row + raw[j + 3]) * vfactor[3]};
        }

        if (!ctx.room(kVertices)) return reject(Fault::capacity);
        WeatherDraw submission;
        submission.kind = WeatherKind::snow;
        submission.first = ctx.batch.weather.used;
        submission.count = kVertices;
        submission.factor = {1.f, 1.f, 1.f, std::bit_cast<float>(ps_alpha)};
        if (!material(ctx, read, WeatherKind::snow, texture, submission)) return false;
        if (!FindOrigin(read, ctx.object, current) || current != origin)
            return reject(Fault::lifetime);

        for (std::uint32_t i = 0; i < kVertices; ++i)
            ctx.batch.weather.vertices[submission.first + i] = vertices[i];
        ctx.commit(submission);
        return true;
    }
};

}  // namespace n3::mission::weather::snow

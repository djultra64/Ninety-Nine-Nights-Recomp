#pragma once

// Observes the RC3 EnvironmentFog draw belonging to mission action 148.
// Authored by djultra64. Include after the mission_weather.h contract.
namespace n3::mission::weather::fog {

inline constexpr std::uint32_t kDrawCaller = 0x82208B60;
inline constexpr std::uint32_t kSubmitCaller = 0x821FDBBC;
inline constexpr std::uint32_t kVtable = 0x8204F148;
inline constexpr std::uint64_t kManager = 0x82B476E4;
inline constexpr std::uint64_t kAreaHandle = 0x82B59050 + 2304;
inline constexpr std::uint32_t kVertexCount = 4000;
inline constexpr std::uint32_t kStride = 28;
inline constexpr std::string_view kTextureFile = "cloud_t2(2).dds";
inline constexpr std::string_view kTextureKey = "CLOUD_T2(2)";

struct Capture {
    Context& ctx;
    std::uint32_t manager{}, handle{};
    bool saw_submit{};

    template<class Memory>
    bool owns(const Memory& read, std::uint32_t owner, std::uint32_t slot) const {
        const std::uint64_t engine = ctx.batch.tag.bank.engine;
        std::uint32_t value, table, limit;
        return engine && owner && ctx.object &&
               read.Word(kManager, value) && value == owner &&
               read.Word(engine + 308, value) && value == owner &&
               read.Word(kAreaHandle, value) && value == slot &&
               read.Word(std::uint64_t{owner} + 136, limit) && limit <= 1000 && slot < limit &&
               read.Word(std::uint64_t{owner} + 4, table) && table &&
               read.Word(std::uint64_t{table} + 4 * slot, value) && value == ctx.object &&
               read.Word(ctx.object, value) && value == kVtable;
    }

    template<class Memory>
    bool open(const Memory& read, std::uint32_t caller) {
        manager = 0;
        saw_submit = false;
        std::uint32_t owner, slot;
        if (caller != kDrawCaller || !read.Word(kManager, owner) ||
            !read.Word(kAreaHandle, slot) || !owns(read, owner, slot))
            return false;
        manager = owner;
        handle = slot;
        return true;
    }

    template<class Memory>
    void submit(const Memory& read, std::uint32_t caller, std::uint32_t device,
                std::uint32_t primitive, std::uint32_t first, std::uint32_t vertices) {
        if (!manager || caller != kSubmitCaller) return;
        ++ctx.batch.diagnostics.weather.fog;
        if (saw_submit) {
            ctx.reject(Fault::order);
            return;
        }
        saw_submit = true;

        const std::uint64_t object = ctx.object;
        const std::uint64_t engine = ctx.batch.tag.bank.engine;
        const std::uint64_t d = device;
        std::uint32_t value, texture_id, vb;
        if (!owns(read, manager, handle)) {
            ctx.reject(Fault::owner);
            return;
        }
        if (!read.Word(object + 8, value) || value != 1 ||
            !read.Word(object + 12, value) || value != 2) {
            ctx.reject(Fault::lifetime);
            return;
        }
        if (!device || device != ctx.device || primitive != 13 || first || vertices != kVertexCount) {
            ctx.reject(Fault::geometry);
            return;
        }

        std::array<char, kTextureFile.size() + 1> texture_file;
        if (!read.Copy(object + 20, texture_file.data(), texture_file.size()) || texture_file.back() ||
            std::string_view(texture_file.data(), kTextureFile.size()) != kTextureFile ||
            !read.Word(object + 156, texture_id) || texture_id >= 1000) {
            ctx.reject(Fault::texture);
            return;
        }

        std::uint32_t declaration_id, declaration_entry, declaration;
        std::uint8_t stride_words;
        if (!read.Word(object + 16, vb) || !vb ||
            !read.Word(d + 12560, value) || value != vb ||
            !read.Word(d + 12556, value) || value ||
            !read.Byte(d + 12688, stride_words) || stride_words != kStride / 4 ||
            !read.Word(object + 148, declaration_id) || declaration_id >= 400 ||
            !read.Word(engine + 4 * (8542 + declaration_id), declaration_entry) || !declaration_entry ||
            !read.Word(std::uint64_t{declaration_entry} + 8, declaration) || !declaration ||
            !read.Word(d + 11408, value) || value != declaration) {
            ctx.reject(Fault::binding);
            return;
        }

        std::uint64_t address;
        if (!emitter::BufferSpan(read, vb, 0, kVertexCount * kStride, false, address)) {
            ctx.reject(Fault::binding);
            return;
        }

        if (!ctx.room(kVertexCount)) {
            ctx.reject(Fault::capacity);
            return;
        }
        WeatherDraw draw{};
        draw.kind = WeatherKind::fog;
        draw.first = ctx.batch.weather.used;
        draw.count = kVertexCount;
        if (!material(ctx, read, WeatherKind::fog, texture_id, draw)) return;
        if (draw.texture >= ctx.catalog.textures.size() ||
            name_of(ctx.catalog.textures[draw.texture].name) != kTextureKey) {
            ctx.reject(Fault::texture);
            return;
        }

        // 821FA9A8 has already uploaded the P0 constants at this call site.
        std::array<float, 4> object_color;
        float height;
        if (!emitter::ReadFloats(read, d + 6016, draw.factor) ||
            !emitter::ReadFloats(read, object + 200, object_color) || draw.factor != object_color ||
            !emitter::ReadFloats(read, d + emitter::kVertexConstants + 7 * 16, draw.particle_info) ||
            !n3::mission::detail::ReadFloat(read, object + 192, height) || draw.particle_info[1] != height) {
            ctx.reject(Fault::factor);
            return;
        }

        auto& output = ctx.batch.weather.vertices;
        constexpr std::uint32_t block_vertices = 32;
        static_assert(block_vertices % 4 == 0 && kVertexCount % 4 == 0);
        constexpr std::uint32_t words_per_vertex = kStride / sizeof(std::uint32_t);
        for (std::uint32_t block = 0; block < kVertexCount; block += block_vertices) {
            const auto count = std::min(block_vertices, kVertexCount - block);
            std::array<std::uint32_t, block_vertices * words_per_vertex> words;
            if (!read.Copy(address + std::uint64_t{block} * kStride, words.data(), count * kStride)) {
                ctx.reject(Fault::geometry);
                return;
            }
            for (std::uint32_t i = 0; i < count; ++i) {
                std::array<float, words_per_vertex> fields;
                for (std::size_t j = 0; j < fields.size(); ++j) {
                    const auto word = std::byteswap(words[i * words_per_vertex + j]);
                    if ((word & 0x7F800000u) == 0x7F800000u) {
                        ctx.reject(Fault::geometry);
                        return;
                    }
                    fields[j] = std::bit_cast<float>(word);
                }
                const auto at = draw.first + block + i;
                WeatherVertex vertex{};
                vertex.x = fields[0];
                vertex.y = fields[1];
                vertex.z = fields[2];
                vertex.dx = fields[3];
                vertex.dy = fields[4];
                vertex.u = fields[5];
                vertex.v = fields[6];
                const auto corner = i & 3u;
                const auto& anchor = corner ? output[at - corner] : vertex;
                const bool right = corner == 1 || corner == 2;
                const bool bottom = corner >= 2;
                if (!(anchor.dx < 0.f && anchor.dy == -anchor.dx) ||
                    vertex.x != anchor.x || vertex.y != anchor.y || vertex.z != anchor.z ||
                    vertex.dx != (right ? -anchor.dx : anchor.dx) ||
                    vertex.dy != (bottom ? -anchor.dy : anchor.dy) ||
                    vertex.u != (right ? 1.f : 0.f) || vertex.v != (bottom ? 1.f : 0.f)) {
                    ctx.reject(Fault::geometry);
                    return;
                }
                output[at] = vertex;
            }
        }

        EmitterBank bank;
        if (!emitter::ReadBank(read, ctx.batch.tag.bank.engine, bank) || bank != ctx.batch.tag.bank) {
            ctx.reject(Fault::bank);
            return;
        }
        if (!owns(read, manager, handle) ||
            !read.Word(object + 8, value) || value != 1 ||
            !read.Word(object + 12, value) || value != 2 ||
            !read.Word(object + 16, value) || value != vb ||
            !read.Word(object + 156, value) || value != texture_id) {
            ctx.reject(Fault::lifetime);
            return;
        }
        ctx.commit(draw);
    }
};

}  // namespace n3::mission::weather::fog

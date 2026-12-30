#pragma once

// Effects with a class of their own in the game's effect manager: ribbons,
// sprites, light shafts, the lens flare and the clouds and water of the orb attacks.
// mission_screen.h reads the passes over the whole image from the same table.
// U only, before the draw thread takes the queues of this bank.
#include "mission_extras.h"
#include "mission_player.h"
#include "mission_screen.h"
#include "mission_unit.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace n3::mission::detail {

namespace effect_detail {

using screen_detail::ReadBlock;

struct ClassRow {
    std::uint32_t vtable;
    std::uint8_t type;
    bool read;  // Here or by another reader of this directory.
};
// What the factory 82208F60 creates.
inline constexpr std::array<ClassRow, 31> kClasses{{
    {0x8204FA48, 0, true}, {0x8204F978, 1, false}, {0x8204F2A4, 2, true}, {0x8204FB0C, 3, true},
    {0x8204F894, 4, true}, {0x8204F738, 5, false}, {0x8204F9C0, 7, false}, {0x8204F180, 8, false},
    {0x8204F024, 9, true}, {0x8204FB30, 10, true}, {0x8204F8B8, 12, true}, {0x8204F3EC, 13, true},
    {0x8204F410, 15, true}, {0x8204F148, 16, true}, {0x8204F434, 17, true}, {0x8204F900, 18, true},
    {0x8204F764, 19, false}, {0x8204F8DC, 20, false}, {0x8204F048, 21, false}, {0x8204F924, 22, true},
    {0x8204F0CC, 23, false}, {0x8204FA7C, 24, false}, {0x8204EF70, 25, false}, {0x8204F1A4, 26, false},
    {0x8204F1C8, 28, false}, {0x8204F788, 29, false}, {0x8204F344, 30, true}, {0x8204F1EC, 31, false},
    {0x8204F7EC, 32, true}, {0x8204F210, 33, false}, {0x8204F99C, 34, false},
}};
inline constexpr std::uint32_t kBladeTrail = 0x8204FA48;
inline constexpr float kFar = 1e6f;

inline float Value(std::uint32_t word) { return std::bit_cast<float>(word); }

// On the guest bits, since the host may be built with fast-math.
inline bool Within(std::uint32_t word, float limit) {
    return (word & 0x7FFFFFFFu) < std::bit_cast<std::uint32_t>(limit);
}
inline bool Positive(std::uint32_t word, float limit) { return word && word < 0x80000000u && Within(word, limit); }

inline bool Point(std::span<const std::uint32_t> words, std::array<float, 3>& out, float limit = kFar) {
    for (std::size_t i = 0; i < 3; ++i) {
        if (!Within(words[i], limit)) return false;
        out[i] = Value(words[i]);
    }
    return true;
}

inline bool Blend(std::uint32_t op, std::uint32_t source, std::uint32_t target, StripBlend& out) {
    if (op > 4 || source > 16 || target > 16) return false;
    out = {static_cast<std::uint8_t>(op), static_cast<std::uint8_t>(source), static_cast<std::uint8_t>(target)};
    return true;
}

// The common part of classes 13 and 15.
template<class Memory>
bool ReadLineHead(const Memory& read, std::uint64_t object, std::span<const std::uint32_t> words, Line& out) {
    const auto word = [&](std::size_t at) { return words[at / 4]; };
    if (!Positive(word(24), 1e4f) || !Positive(word(28), 1e5f) || !Within(word(224), 100.f) ||
        !Blend(word(208), word(212), word(216), out.blend) ||
        !ReadAssetName(read, static_cast<std::uint32_t>(object + 80), out.texture)) return false;
    out.width = Value(word(24));
    out.step = Value(word(28));
    out.alpha = Value(word(224));
    out.born = word(44);
    out.animated = word(48) >> 24;
    out.normalized = word(48) >> 8 & 255;
    if (out.animated) {
        if (!Positive(word(220), 1e6f)) return false;
        out.period = Value(word(220));
    }
    return true;
}

// Two rings of the same size, points at +72 and directions at +68.
template<class Memory>
bool ReadTrail(const Memory& read, std::span<const std::uint32_t> words, std::uint32_t now,
               const World* last, LineBatch& out, Line& line) {
    const auto word = [&](std::size_t at) { return words[at / 4]; };
    const auto count = word(64), oldest = word(300);
    if (count < 2) return true;
    if (count > LineBatch::kLinePoints || oldest >= count || !Positive(word(292), 1e4f)) return false;
    line.capacity = static_cast<std::uint32_t>(Value(word(292)));
    line.pushed = word(308);
    if (count > line.capacity) return false;
    // The draw thread rebuilds the strip only after a new point, and dates it
    // with the clock of that moment.
    line.stamp = now;
    if (!word(20)) {
        line.stamp = line.pushed;
        if (last)
            for (const auto& old : std::span(last->extras.lines.list).first(last->extras.lines.count))
                if (old.kind == LineKind::trail && old.slot == line.slot && old.born == line.born &&
                    old.pushed == line.pushed) line.stamp = old.stamp;
    }
    // 82206450. The ribbon grows with its age, and shrinks once it is left alone.
    const float left = static_cast<float>(line.capacity) - static_cast<float>(now - line.pushed);
    const float age = static_cast<float>(now - line.born);
    line.life = age > left ? left : age > 0.f ? age : 1.f;
    if (!(line.life > 0.f)) return true;
    if (out.count == out.list.size() || count > out.points.size() - out.used) {
        ++out.dropped;
        return true;
    }
    std::array<std::uint32_t, 3 * LineBatch::kLinePoints> places, ways;
    if (!ReadBlock(read, word(72), std::span(places).first(3 * count)) ||
        !ReadBlock(read, word(68), std::span(ways).first(3 * count))) return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto at = 3 * ((oldest + i) % count);
        auto& point = out.points[out.used + i];
        if (!Point(std::span(places).subspan(at, 3), point.position) ||
            !Point(std::span(ways).subspan(at, 3), point.direction)) return false;
    }
    line.first = out.used;
    line.count = count;
    out.used += count;
    out.list[out.count++] = line;
    return true;
}

// The strips queued in this step. The last one wins (82204958).
template<class Memory>
bool ReadBatch(const Memory& read, std::span<const std::uint32_t> words, std::uint32_t bank,
               std::uint32_t now, LineBatch& out, Line& line) {
    const auto word = [&](std::size_t at) { return words[at / 4]; };
    const auto first = word(264 + 16 * bank), end = word(268 + 16 * bank);
    if (!first || end == first) return true;
    if (end < first || (end - first) % 4 || (end - first) / 4 > 256) return false;
    std::uint32_t strip, count, address;
    if (!read.Word(end - 4, strip) || !read.Word(strip, count) || !read.Word(std::uint64_t{strip} + 4, address))
        return false;
    count = std::min(count, 12u);
    line.capacity = word(16);
    line.pushed = line.stamp = now;
    if (count < 2 || count > line.capacity) return true;
    if (line.capacity > 1000) return false;
    if (out.count == out.list.size() || count > out.points.size() - out.used) {
        ++out.dropped;
        return true;
    }
    std::array<std::uint32_t, 36> places;
    if (!ReadBlock(read, address, std::span(places).first(3 * count))) return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        auto& point = out.points[out.used + i];
        point.direction = {};
        if (!Point(std::span(places).subspan(3 * i, 3), point.position)) return false;
    }
    line.first = out.used;
    line.count = count;
    out.used += count;
    out.list[out.count++] = line;
    return true;
}

// The swing goes on in the points of the previous step, since the draw thread keeps
// only its triangles. This step queued what is new, usually one record per swing.
template<class Memory>
bool ReadBlade(const Memory& read, std::uint64_t object, const Step& step, std::uint32_t now,
               const World* last, BladeTrails& out, std::uint16_t slot, std::uint8_t priority) {
    constexpr std::uint32_t record = 12;  // Words: base, tip and the next ones of both.
    std::array<std::uint32_t, 8> words;   // From the life at +388 to the start at +416.
    std::array<std::uint32_t, 3> blend;
    std::array<std::uint32_t, 2> queue;
    if (!ReadBlock(read, object + 388, words) || !ReadBlock(read, object + 0x20000 + 13412, blend) ||
        !ReadBlock(read, object + 144500 + 16 * std::uint64_t{step.bank}, queue)) return false;
    const auto [first, end] = queue;
    if (end < first || (end - first) % (4 * record) || (!first && end)) return false;
    const auto fresh = (end - first) / (4 * record);
    const auto start = Within(words[7], 1e9f) ? static_cast<std::uint32_t>(Value(words[7])) : UINT32_MAX;
    const BladeTrail* old = nullptr;
    if (last)
        for (const auto& other : std::span(last->extras.blades.list).first(last->extras.blades.count))
            if (other.slot == slot && other.start == start) old = &other;
    if (!fresh && !old) return true;
    if (fresh > 8 || start == UINT32_MAX || !Positive(words[0], 1e4f)) return false;
    const float life = std::min(Value(words[0]), float(BladeTrail::kPoints));
    if (!fresh && static_cast<float>(now - old->points[old->count - 1].tick) > life) return true;
    if (out.count == out.list.size()) {
        ++out.dropped;
        return true;
    }
    auto& trail = out.list[out.count];
    trail.slot = slot;
    trail.priority = priority;
    trail.start = start;
    trail.life = life;
    trail.count = 0;
    trail.texture = trail.normals = {};
    if (!Blend(blend[0], blend[1], blend[2], trail.blend) ||
        !ReadTrailTextureName(read, step.engine, words[2], static_cast<std::uint32_t>(object), trail.texture))
        return false;
    // 82217528. Its default is at +468, and losing it only costs the refraction.
    if (auto handle = words[3]; (handle != UINT32_MAX || read.Word(object + 468, handle)) && handle != UINT32_MAX &&
        !ReadTrailTextureName(read, step.engine, handle, static_cast<std::uint32_t>(object), trail.normals))
        trail.normals = {};
    if (old) {
        trail.count = old->count;
        std::copy_n(old->points.begin(), old->count, trail.points.begin());
    }
    for (std::uint32_t i = 0; i < fresh; ++i) {
        std::array<std::uint32_t, record> raw;
        BladePoint point{};
        point.tick = now;
        const auto part = [&](std::size_t at) { return std::span(raw).subspan(3 * at, 3); };
        if (!ReadBlock(read, first + std::uint64_t{4 * record} * i, raw) || !Point(part(0), point.base) ||
            !Point(part(1), point.tip) || !Point(part(2), point.next_base) || !Point(part(3), point.next_tip))
            return false;
        // The draw thread may not have taken the queue since this bank was last written.
        const auto known = std::span(trail.points).first(trail.count).last(std::min(trail.count, 4u));
        if (std::ranges::any_of(known, [&](const BladePoint& p) {
                return p.base == point.base && p.tip == point.tip && p.next_tip == point.next_tip; })) continue;
        if (trail.count == trail.points.size()) {
            std::shift_left(trail.points.begin(), trail.points.end(), 1);
            --trail.count;
        }
        trail.points[trail.count++] = point;
    }
    if (trail.count) ++out.count;
    return true;
}

template<class Memory>
bool ReadSprites(const Memory& read, std::uint64_t object, std::uint32_t bank, SpriteBatch& out,
                 SpriteGroup& group) {
    std::array<std::uint32_t, 12> words;  // From +148 to the life at +192.
    std::array<std::uint32_t, 2> queue;
    std::uint32_t alpha;
    if (!ReadBlock(read, object + 148, words) || !read.Word(object + 1400, alpha) ||
        !ReadBlock(read, object + 1440 + 16 * bank, queue)) return false;
    const auto word = [&](std::size_t at) { return words[(at - 148) / 4]; };
    const auto [first, end] = queue;
    if (!first || end == first) return true;
    if (end < first || (end - first) % 12) return false;
    // 82206EF8 keeps the first hundred.
    const auto count = std::min((end - first) / 12, SpriteBatch::kGroupPoints);
    if (!Positive(word(188), 1e5f) || !Within(alpha, 100.f) ||
        !Blend(word(172), word(176), word(180), group.blend) ||
        !ReadAssetName(read, static_cast<std::uint32_t>(object + 20), group.texture)) return false;
    group.radius = Value(word(188));
    group.alpha = Value(alpha);
    if (out.count == out.list.size() || count > out.points.size() - out.used) {
        ++out.dropped;
        return true;
    }
    std::array<std::uint32_t, 3 * SpriteBatch::kGroupPoints> places;
    if (!ReadBlock(read, first, std::span(places).first(3 * count))) return false;
    for (std::uint32_t i = 0; i < count; ++i)
        if (!Point(std::span(places).subspan(3 * i, 3), out.points[out.used + i])) return false;
    group.first = out.used;
    group.count = count;
    out.used += count;
    out.list[out.count++] = group;
    return true;
}

// 822038C8 appends one record per tree and 82202970 marks those in view.
template<class Memory>
bool ReadTreeShafts(const Memory& read, std::uint64_t object, LightShafts& out) {
    constexpr std::uint32_t bytes = 1104, row = 20;
    const auto fault = [&](ShaftFault what) {
        out.faults |= 1u << static_cast<unsigned>(what);
        return false;
    };
    std::array<std::uint32_t, 2> range;
    if (!ReadBlock(read, object + 60, range)) return fault(ShaftFault::list);
    const auto [first, end] = range;
    if (end < first || (end - first) % bytes || (end - first) / bytes > 4096 || (!first && end))
        return fault(ShaftFault::list);
    for (std::uint64_t at = first; at < end; at += bytes) {
        bool visible;
        std::array<std::uint32_t, 264> words;  // Count, textures, sizes, directions and places.
        if (!ReadByte(read, at + 1088, visible)) return fault(ShaftFault::record);
        if (!visible) continue;
        if (!ReadBlock(read, at, words)) return fault(ShaftFault::record);
        if (words[0] >= 0x80000000u) continue;  // The game compares it as signed.
        if (words[0] > row) return fault(ShaftFault::count);
        for (std::uint32_t i = 0; i < words[0]; ++i) {
            const auto part = [&](std::size_t from) { return std::span(words).subspan(from / 4 + 4 * i, 3); };
            const auto lose = [&](ShaftFault what) {
                ++out.dropped;
                fault(what);
            };
            const auto size = part(96);
            LightShaft shaft;
            shaft.texture = words[1 + i];
            if (shaft.texture > 3) lose(ShaftFault::texture);
            else if (!Positive(size[0], 1e6f) || !Positive(size[2], 1e5f)) lose(ShaftFault::size);
            else if (!Point(part(416), shaft.direction, 1.01f)) lose(ShaftFault::direction);
            else if (!Point(part(736), shaft.position)) lose(ShaftFault::place);
            else if (out.count == out.list.size()) lose(ShaftFault::room);
            else {
                shaft.length = Value(size[0]);
                shaft.width = Value(size[2]);
                out.list[out.count++] = shaft;
            }
        }
    }
    return true;
}

// The streaks of 82202C48. They do not depend on the trees: the PH_ maps have no others.
template<class Memory>
bool ReadSunRays(const Memory& read, LightShafts& out) {
    constexpr std::uint32_t reach = 0x825DB610, pending = 0x825DB614, table = 0x82B48570, widths = 0x82B613F8;
    // 82587570 fills the table with points up to 1.24 million away, before the .04 of `reach`.
    constexpr float raw_limit = 1e8f;
    const auto fault = [&](ShaftFault what) {
        out.faults |= 1u << static_cast<unsigned>(what);
        return false;
    };
    bool unset;
    float scale;
    std::array<std::uint32_t, 8 * LightShafts::kRays> ends;
    std::array<std::uint32_t, LightShafts::kRays> wide;
    if (!ReadByte(read, pending, unset) || !ReadFloat(read, reach, scale) || !ReadBlock(read, table, ends) ||
        !ReadBlock(read, widths, wide)) return fault(ShaftFault::ray_state);
    if (unset) return true;  // The first draw picks the widths at random.
    for (std::uint32_t i = 0; i < LightShafts::kRays; ++i) {
        auto& ray = out.rays[i];
        if (!Point(std::span(ends).subspan(8 * i, 3), ray.from, raw_limit) ||
            !Point(std::span(ends).subspan(8 * i + 4, 3), ray.to, raw_limit)) return fault(ShaftFault::ray_ends);
        if (!Positive(wide[i], 1e5f)) return fault(ShaftFault::ray_width);
        for (std::size_t k = 0; k < 3; ++k) {
            ray.from[k] *= scale;
            ray.to[k] *= scale;
            if (!(std::abs(ray.from[k]) < kFar && std::abs(ray.to[k]) < kFar)) return fault(ShaftFault::ray_ends);
        }
        ray.width = Value(wide[i]);
    }
    out.rays_on = true;
    return true;
}

template<class Memory>
bool ReadFlare(const Memory& read, std::uint64_t object, LensFlare& out) {
    std::array<std::uint32_t, 3> sun;
    std::uint32_t pieces;
    if (!ReadBlock(read, object + 28, sun) || !read.Word(object + 48, pieces) || pieces != 9 ||
        !Point(sun, out.sun, 100.f)) return false;
    const auto [x, y, z] = out.sun;
    const float length = std::sqrt(x*x + y*y + z*z);
    if (!(length > 1e-3f)) return false;
    for (auto& value : out.sun) value /= length;
    out.on = true;
    return true;
}

template<class Memory>
bool ReadStones(const Memory& read, std::uint64_t object, StoneFields& out, StoneField& field) {
    std::array<std::uint32_t, 39> words;  // Up to the vertex buffers at +156.
    if (!ReadBlock(read, object, words)) return false;
    const auto word = [&](std::size_t at) { return words[at / 4]; };
    const auto state = word(48);
    if (!state || state == 6) return true;  // 821F9E68
    if (state > 3 || !Within(word(88), 100.f) || !Point(std::span(words).subspan(4), field.centre) ||
        !Point(std::span(words).subspan(8), field.inhale)) return false;
    field.state = static_cast<std::uint8_t>(state);
    field.pull = Value(word(88));
    for (std::size_t i = 0; i < 2; ++i) {
        auto& layer = field.layers[i];
        const auto jitter = 112 + 28 * i;
        const auto low = static_cast<std::int32_t>(word(jitter)), high = static_cast<std::int32_t>(word(jitter + 4));
        layer.count = word(60 + 4 * i);
        if (!layer.count || layer.count > 256 || !Positive(word(52 + 4 * i), 1e5f) ||
            !Within(word(80 + 4 * i), kFar) || !Within(word(jitter + 8), 1e4f) || !Within(word(jitter + 12), 1e4f) ||
            low < -100'000 || low > 100'000 || high < -100'000 || high > 100'000) return false;
        layer.extent = Value(word(52 + 4 * i));
        layer.lift = Value(word(80 + 4 * i));
        // 821F97B8 draws an integer between both and multiplies it by ten.
        layer.jitter = {10.f * static_cast<float>(std::min(low, high)), 10.f * static_cast<float>(std::max(low, high))};
        layer.size = {Value(word(jitter + 8)), Value(word(jitter + 12))};
    }
    if (out.count == out.list.size()) ++out.dropped;
    else out.list[out.count++] = field;
    return true;
}

// 8221F558 poses two graphic objects alike, the points at +16 and the solid cloud at +20.
template<class Memory>
bool ReadSparks(const Memory& read, std::uint64_t object, const UnitStep& units, SparkClouds& out,
                SparkCloud& cloud) {
    std::array<std::uint32_t, 10> words;
    bool finite;
    if (!ReadBlock(read, object, words)) return false;
    const auto word = [&](std::size_t at) { return words[at / 4]; };
    const auto points = word(16), solid = word(20);
    if (points >= 0x80000000u || solid >= 0x80000000u || !word(36)) return true;  // No models, or no pose yet.
    if (!units.ready || !Positive(word(36), 1e5f)) return false;
    // Like any other object, it is only drawn if it was submitted and some camera saw it.
    if (!units.published.Has(points) || !units.published.Has(solid)) return true;
    const auto seen = units.posed.Has(points) ? points : solid;
    if (!units.posed.Has(seen)) return !units.partial;
    std::uint32_t graphic, joints, skeleton, palette;
    const auto bank = units.step.bank;
    if (!Resolve(read, units.objects, solid, graphic) ||
        !ReadMatrices(read, std::uint64_t{graphic} + 16 + 64 * bank, &cloud.solid, 1, finite) || !finite ||
        !Resolve(read, units.objects, points, graphic) ||
        !ReadMatrices(read, std::uint64_t{graphic} + 16 + 64 * bank, &cloud.points, 1, finite) || !finite ||
        !Resolve(read, units.objects, seen, graphic) || !read.Word(std::uint64_t{graphic} + 220, skeleton) ||
        !skeleton || !read.Word(std::uint64_t{skeleton} + 12, joints) || joints != SparkCloud::kJoints ||
        !read.Word(std::uint64_t{graphic} + 376 + 4 * bank, palette) || !palette) return false;
    // 8221F558 advances the cursor after it poses the models.
    cloud.cursor = std::max(Value(word(36)) - 1.f, 0.f);
    cloud.fade = std::clamp(1.f - (cloud.cursor - 210.f) * .05f, 0.f, 1.f);
    cloud.object = points;
    if (out.count == out.list.size()) {
        ++out.dropped;
        return true;
    }
    if (!ReadMatrices(read, palette, cloud.palette.data(), joints, finite) || !finite) return false;
    out.list[out.count++] = cloud;
    return true;
}

// 8221C088 moves the sheet as it draws it, on the draw thread. What is here is the last one drawn.
template<class Memory>
bool ReadLiquid(const Memory& read, std::uint64_t object, Liquids& out, Liquid& liquid) {
    constexpr std::uint32_t stride = 12;  // Words: position, normal and texture coordinates.
    std::array<std::uint32_t, 13> words;  // From the life at +268 to the triangles at +312.
    std::uint32_t vertices;
    bool active;
    if (!ReadByte(read, object + 256, active)) return false;
    if (!active) return true;
    if (!ReadByte(read, object + 16, liquid.flat) || !read.Word(object + 96, vertices) ||
        !ReadBlock(read, object + 268, words)) return false;
    const auto word = [&](std::size_t at) { return words[(at - 268) / 4]; };
    const auto side = word(300);
    if (!vertices || side < 2 || side > Liquids::kSide || word(304) != side || word(308) != side * side ||
        !Within(word(268), 1e6f) || !Within(word(272), 1e6f)) return false;
    liquid.side = side;
    liquid.life = Value(word(268));
    liquid.elapsed = Value(word(272));
    if (!(liquid.elapsed < liquid.life)) return true;
    if (out.count == out.list.size() || side * side > out.points.size() - out.used) {
        ++out.dropped;
        return true;
    }
    std::array<std::uint32_t, stride * Liquids::kSide> row;
    for (std::uint32_t i = 0; i < side; ++i) {
        const auto line = std::span(row).first(stride * side);
        if (!ReadBlock(read, vertices + std::uint64_t{4 * stride} * side * i, line)) return false;
        for (std::uint32_t j = 0; j < side; ++j)
            if (!Point(line.subspan(stride * j, 3), out.points[out.used + side * i + j])) return false;
    }
    liquid.first = out.used;
    out.used += side * side;
    out.list[out.count++] = liquid;
    return true;
}

}  // namespace effect_detail

template<class Memory>
void ReadEffectClasses(const Memory& read, const UnitStep& units, const Step& step, const World* last, Extras& out) {
    using namespace effect_detail;
    std::uint32_t manager, table, count, now;
    std::array<std::uint32_t, screen_detail::kManagerSlots> slots;
    if (!read.Word(screen_detail::kEffectManager, manager)) {
        ++out.faults.lines;
        return;
    }
    if (!manager) return;
    if (!read.Word(std::uint64_t{manager} + 4, table) || !table ||
        !read.Word(std::uint64_t{manager} + 136, count) || count > slots.size() ||
        !read.Word(screen_detail::kEffectTick, now) || !ReadBlock(read, table, std::span(slots).first(count))) {
        ++out.faults.lines;
        return;
    }
    out.blades.now = now;
    for (std::uint32_t slot = 0; slot < count; ++slot) {
        if (!slots[slot]) continue;
        const std::uint64_t object = slots[slot];
        std::array<std::uint32_t, 4> head;  // Vtable, priority, state and life.
        if (!ReadBlock(read, object, head)) {
            ++out.faults.lines;
            continue;
        }
        const auto place = static_cast<std::uint16_t>(slot);
        const auto priority = static_cast<std::uint8_t>(head[1]);
        // Its first points are still queued: only the draw thread sets state 1.
        if (head[0] == kBladeTrail) {
            if (head[2] != 3 && head[3] == 2 && head[1] <= 2 &&
                !ReadBlade(read, object, step, now, last, out.blades, place, priority)) ++out.faults.blades;
            continue;
        }
        // 82208998 draws states 1 and 4 with life 2, in three passes by priority.
        if ((head[2] != 1 && head[2] != 4) || head[3] != 2 || head[1] > 2) continue;
        const auto type = std::ranges::find(kClasses, head[0], &ClassRow::vtable);
        if (type == kClasses.end()) {
            out.unknown_classes |= std::uint64_t{1} << 63;
            continue;
        }
        if (!type->read) out.unknown_classes |= std::uint64_t{1} << type->type;
        switch (type->type) {
        case 2:
            out.flare.slot = place;
            out.flare.priority = priority;
            if (!ReadFlare(read, object, out.flare)) {
                out.flare = {};
                ++out.faults.flare;
            }
            break;
        case 3: {
            Liquid liquid{.slot = place, .priority = priority};
            if (!ReadLiquid(read, object, out.liquids, liquid)) ++out.faults.liquids;
            break;
        }
        case 9: {
            StoneField field{.slot = place, .priority = priority};
            if (!ReadStones(read, object, out.stones, field)) ++out.faults.stones;
            break;
        }
        case 10: {
            SparkCloud cloud{.slot = place, .priority = priority, .palette = {}};
            if (!ReadSparks(read, object, units, out.sparks, cloud)) ++out.faults.sparks;
            break;
        }
        case 13:
        case 15: {
            const bool trail = type->type == 15;
            std::array<std::uint32_t, 78> words{};  // Class 13 ends at +292.
            Line line{.slot = place, .priority = priority, .kind = trail ? LineKind::trail : LineKind::batch};
            if (!ReadBlock(read, object, std::span(words).first(trail ? 78 : 73)) ||
                !ReadLineHead(read, object, words, line) ||
                !(trail ? ReadTrail(read, words, now, last, out.lines, line)
                        : ReadBatch(read, words, step.bank, now, out.lines, line))) ++out.faults.lines;
            break;
        }
        case 17: {
            SpriteGroup group{.slot = place, .priority = priority};
            if (!ReadSprites(read, object, step.bank, out.sprites, group)) ++out.faults.sprites;
            break;
        }
        case 30:
            out.shafts.slot = place;
            out.shafts.priority = priority;
            // Whatever one of the two parts could read stays.
            out.faults.shafts += !ReadTreeShafts(read, object, out.shafts);
            out.faults.shafts += !ReadSunRays(read, out.shafts);
            break;
        }
    }
}

}  // namespace n3::mission::detail

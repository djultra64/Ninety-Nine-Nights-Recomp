#pragma once

// Full-screen state of one completed step: the exposure of the bloom pass, the
// passes drawn over the scene and the blur of the special mode. Everything is
// optional. An unknown or inconsistent effect is left out and counted, never
// a reason to reject the world around it.
#include "mission_sample.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <span>
#include <tuple>

namespace n3::mission {

// rgb = saturate((scene + add) * scene_gain + glow.rgb * (highlight * glow.a + glow_gain))
// The defaults leave the scene untouched, as the game does with the pass off.
struct Bloom {
    float scene{1.f}, glow{}, highlight{};
    float threshold{1.f};  // At one or above no pixel is a highlight.
    std::array<float, 3> add{};
};

enum class ScreenPass : std::uint8_t {
    zoom,       // Type 4. Previous image, scaled and shaken towards the edges.
    spiral,     // Type 12. Previous image, smeared around a moving centre.
    vignette,   // Type 18. Noise darkening, the only pass that reads no history.
    echo,       // Type 22, technique 0. Previous image over the whole screen.
    echo_edge,  // Type 22, technique 1. The same, fading in from the centre.
};

struct ScreenEffect {
    ScreenPass pass{};
    std::uint8_t priority{};
    std::uint16_t slot{};  // Manager slot. Interpolate only between equal pass and slot.
    // rgb multiplies the image that is read. Alpha is the weight of one 25 ms
    // step: raise it to the elapsed steps instead of applying it per image.
    std::array<float, 4> colour{1.f, 1.f, 1.f, 1.f};
    std::array<float, 2> jitter{};  // zoom
    float scale{1.f};               // zoom, in (0, 1]
    std::array<float, 4> mask{};    // zoom: {-, edge, -, gain}. vignette: c in the pixel shader.
    std::uint32_t side{1}, cell{};  // echo: tile of a square atlas.
};

// Blur by view depth. The planes lie at distance + far_edge + far_step * k / 4 and at
// distance - near_edge - near_step * k / 2, in world units.
struct Focus {
    bool on{};
    float distance{}, near_edge{}, far_edge{}, near_step{}, far_step{};
};

inline constexpr std::uint32_t kMaxScreenEffects = 8;

struct Screen {
    bool valid{};         // False when bloom, focus and blur could not be read. Keep the last ones.
    std::uint8_t blur{};  // 0 off, 8 red vignette, 9 white vignette.
    std::uint32_t blur_tick{}, effect_tick{};  // One per 25 ms step.
    Bloom bloom{};
    Focus focus{};
    std::uint32_t count{}, omitted{};
    std::array<ScreenEffect, kMaxScreenEffects> effects{};  // In the game's draw order.
};

namespace detail {

namespace screen_detail {

inline constexpr std::uint32_t kEffectManager = 0x82B476E4;
inline constexpr std::uint32_t kEffectTick = 0x82B4767C;  // Advanced once per manager update.
inline constexpr std::uint32_t kBlizzard = 0x82B5A334;    // Slot drawn by mission_snow.h.
inline constexpr std::uint32_t kSequence = 0x82B47684;
inline constexpr std::uint32_t kShots = 0x825DA32C;       // Tested by 82247480.
inline constexpr std::uint32_t kManagerSlots = 1000;
inline constexpr std::uint32_t kPriorities = 3;           // 82208998 makes three passes.

struct EffectClass {
    std::uint32_t vtable, type, bytes;
};
inline constexpr std::array<EffectClass, 4> kClasses{{
    {0x8204F894, 4, 120}, {0x8204F8B8, 12, 72}, {0x8204F900, 18, 84}, {0x8204F924, 22, 64},
}};

template<class Memory>
bool ReadBlock(const Memory& read, std::uint64_t address, std::span<std::uint32_t> words) {
    if (!read.Copy(address, words.data(), words.size_bytes())) return false;
    for (auto& word : words) word = std::byteswap(word);
    return true;
}

// Inspect the guest words, since the host may be built with fast-math.
template<std::size_t N>
bool Floats(std::span<const std::uint32_t> words, std::size_t offset, std::array<float, N>& out) {
    for (std::size_t i = 0; i < N; ++i) {
        const auto word = words[offset / 4 + i];
        if ((word & 0x7FFFFFFFu) > std::bit_cast<std::uint32_t>(1000.f)) return false;
        out[i] = std::bit_cast<float>(word);
    }
    return true;
}

struct Post {
    std::uint32_t object{}, history{};
    std::array<std::uint32_t, 19> words{};  // From +0 to the blur mode at +72.
    bool operator==(const Post&) const = default;
};

template<class Memory>
bool ReadPost(const Memory& read, const Step& step, Post& out) {
    return read.Word(std::uint64_t{step.engine} + 304, out.object) && out.object &&
           ReadBlock(read, out.object, out.words) &&
           read.Word(std::uint64_t{out.object} + 124, out.history);
}

inline void AcceptPost(const Post& post, Screen& out) {
    // 822AB460 leaves the image alone in both cases, blur included.
    if (!post.words[1] || post.history == UINT32_MAX) {
        out.valid = true;
        return;
    }
    std::array<float, 4> gains;
    std::array<float, 3> add;
    const auto value = [&](std::size_t i) { return std::bit_cast<float>(post.words[i]); };
    if (!Floats(post.words, 8, gains) || !Floats(post.words, 48, add)) return;
    out.bloom = {gains[0], gains[1], gains[2], gains[3], add};
    out.focus = {post.words[6] != 0, value(7), value(9), value(8), value(11), value(10)};
    // The game sets distances without a bound. Only an unusable one turns it off.
    for (std::size_t i = 7; i <= 11; ++i)
        if ((post.words[i] & 0x7F800000u) == 0x7F800000u) out.focus = {};
    const auto mode = post.words[18];
    out.blur = mode == 8 || mode == 9 ? static_cast<std::uint8_t>(mode) : 0;
    out.valid = true;
}

// The effects stop during a cinematic sequence and during some super attacks.
// A failed read counts as stopped, because an extra pass would be visible.
template<class Memory>
bool Suspended(const Memory& read) {
    std::uint32_t sequence, index, shot;
    std::uint8_t flag;
    if (!read.Word(kSequence, sequence) ||
        (sequence && (!read.Copy(std::uint64_t{sequence} + 52, &flag, 1) || flag)) ||
        !read.Word(kShots + 40, index)) return true;
    if (index == UINT32_MAX) return false;
    if (index >= 256 || !read.Word(std::uint64_t{kShots} + 60 + 4 * index, shot) || !shot ||
        !read.Copy(std::uint64_t{shot} + 8, &flag, 1)) return true;
    return flag && (!read.Copy(std::uint64_t{shot} + 1081, &flag, 1) || flag);
}

struct Object {
    std::uint32_t address{};
    std::array<std::uint32_t, 30> words{};
    bool operator==(const Object&) const = default;
};

template<class Memory>
const EffectClass* ReadObject(const Memory& read, std::uint64_t entry, Object& out) {
    std::uint32_t vtable;
    if (!read.Word(entry, out.address) || !out.address || !read.Word(out.address, vtable))
        return nullptr;
    const auto type = std::ranges::find(kClasses, vtable, &EffectClass::vtable);
    if (type == kClasses.end() ||
        !ReadBlock(read, out.address, std::span(out.words).first(type->bytes / 4)))
        return nullptr;
    return &*type;
}

inline bool Decode(std::span<const std::uint32_t> words, std::uint32_t type,
                   std::uint32_t tick, ScreenEffect& out) {
    switch (type) {
    case 4: {
        std::array<float, 1> scale;
        if (!Floats(words, 28, scale) || !Floats(words, 68, out.mask) ||
            !Floats(words, 92, out.jitter) || !Floats(words, 104, out.colour)) return false;
        out.pass = ScreenPass::zoom;
        out.scale = scale[0];
        // Within this bound no pixel samples outside of the previous image.
        const float reach = (1.f - out.scale) * .5f + 1e-4f;
        return out.scale > 0.f && out.scale <= 1.f &&
               std::abs(out.jitter[0]) <= reach && std::abs(out.jitter[1]) <= reach;
    }
    case 12:
        out.pass = ScreenPass::spiral;
        out.colour[3] = .6f;
        return true;
    case 18: {
        std::array<float, 5> values;
        if (!Floats(words, 64, values)) return false;
        out.pass = ScreenPass::vignette;
        out.colour = {0.f, 0.f, 0.f, 1.f};
        out.mask = {values[0], values[4] * values[1], values[2], values[3]};
        return std::abs(values[2]) > 1e-3f;  // Divisor of the noise coordinate.
    }
    case 22: {
        std::array<float, 1> alpha;
        const auto technique = words[14], side = words[10], period = words[11];
        if (technique > 1 || !Floats(words, 36, alpha)) return false;
        out.pass = technique ? ScreenPass::echo_edge : ScreenPass::echo;
        out.colour[3] = alpha[0];
        if (!technique && side >= 1 && side <= 16 && period) {
            out.side = side;
            out.cell = (tick - words[8]) / period % (side * side);
        }
        return true;
    }
    }
    return false;
}

template<class Memory>
void ReadEffects(const Memory& read, std::uint32_t history, Screen& out) {
    std::uint32_t manager, table, count;
    if (!read.Word(kEffectManager, manager) || !manager ||
        !read.Word(std::uint64_t{manager} + 4, table) || !table ||
        !read.Word(std::uint64_t{manager} + 136, count)) return;
    std::uint32_t blizzard;
    if (!read.Word(kBlizzard, blizzard)) blizzard = UINT32_MAX;
    const bool suspended = Suspended(read);
    count = std::min(count, kManagerSlots);
    for (std::uint32_t slot = 0; slot < count; ++slot) {
        const auto entry = std::uint64_t{table} + 4 * slot;
        Object object, again;
        const auto* type = ReadObject(read, entry, object);
        // Handlers of these classes draw in state 1 only, once updated to life 2.
        if (!type || object.words[2] != 1 || object.words[3] != 2) continue;
        const bool ungated = type->type == 22 && object.words[15] >> 24;
        if (suspended && !ungated) continue;
        // Flashes and the blizzard share class 22, with a texture of their own.
        if (type->type == 22 && (history == UINT32_MAX || object.words[6] != history)) {
            out.omitted += slot != blizzard;
            continue;
        }
        ScreenEffect effect;
        if (object.words[1] >= kPriorities || out.count == out.effects.size() ||
            ReadObject(read, entry, again) != type || again != object ||
            !Decode(object.words, type->type, out.effect_tick, effect)) {
            ++out.omitted;
            continue;
        }
        effect.colour[3] = std::clamp(effect.colour[3], 0.f, 1.f);
        effect.priority = static_cast<std::uint8_t>(object.words[1]);
        effect.slot = static_cast<std::uint16_t>(slot);
        out.effects[out.count++] = effect;
    }
    std::ranges::sort(std::span(out.effects).first(out.count), {}, [](const ScreenEffect& e) {
        return std::tuple(e.priority, e.slot);
    });
}

}  // namespace screen_detail

// U only, after ReadStep accepted this step. The caller validates the step
// again before publishing, like for the other fields without a bank.
template<class Memory>
Screen ReadScreen(const Memory& read, const Step& step) {
    using namespace screen_detail;
    Screen out;
    // The blur runs on the counter that 8224AEA0 stores per bank as the serial.
    out.blur_tick = step.serial;
    Post post, again;
    const bool stable = ReadPost(read, step, post) && ReadPost(read, step, again) && post == again;
    if (stable) AcceptPost(post, out);
    if (read.Word(kEffectTick, out.effect_tick))
        ReadEffects(read, stable ? post.history : UINT32_MAX, out);
    return out;
}

}  // namespace detail

}  // namespace n3::mission

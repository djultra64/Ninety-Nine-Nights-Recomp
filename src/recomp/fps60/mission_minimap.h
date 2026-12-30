#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

namespace n3::mission {

struct MinimapRect {
    std::int32_t x, y, width, height;
    constexpr bool operator==(const MinimapRect&) const = default;
};

inline constexpr MinimapRect kMinimapQuad{924, 62, 300, 300};

// An empty source leaves the guest's UV window and destination untouched.
struct MinimapView { MinimapRect source{}, output{}; };

// Both passes must sample exactly the same window. Keep the diameter of
// VF_IN's disc (180 HUD units) even when the level uses a larger atlas.
// The mask endpoints are integral, but their midpoint may be a half texel.
constexpr MinimapView minimap_view(int extent, int left, int top, int size) {
    if ((extent != 256 && extent != 512) || size < 32 || size > 256) return {};
    const int cx2 = left * 2 + size, cy2 = top * 2 + size;
    if (cx2 < 0 || cx2 > extent * 2 || cy2 < 0 || cy2 > extent * 2) return {};
    const int span = std::min(256, (size * 5 + 1) / 3);
    const int side = (180 * span + size / 2) / size;
    const int x = std::clamp((cx2 - span) / 2, 0, extent - span);
    const int y = std::clamp((cy2 - span) / 2, 0, extent - span);
    // At map edges, compensate the clamped UVs in screen space.
    const auto offset = [=](int delta2) {
        return (delta2 * side + span) / (2 * span);
    };
    constexpr auto q = kMinimapQuad;
    return {{x, y, span, span},
            {q.x + q.width / 2 - offset(cx2 - 2 * x),
             q.y + q.height / 2 - offset(cy2 - 2 * y), side, side}};
}

// Mirror both projections of 821F3CF0, then truncate the mask origin
// and diameter separately as in 821F67E8. Read once per HUD submission.
template<class Memory>
MinimapView minimap_frame(const Memory& read, std::uint32_t map, std::uint32_t player_slot) {
    std::uint32_t width, height, actor;
    const auto number = [&](std::uint64_t at, float& out) {
        std::uint32_t word;
        return read.Word(at, word) && std::isfinite(out = std::bit_cast<float>(word));
    };
    const std::uint64_t m = map;
    float size, dx, dy, x, z;
    if (!map || !read.Word(m + 32, width) || (width != 256 && width != 512) ||
        !read.Word(m + 36, height) || height != width ||
        !number(m + 28, size) || size < 32 || size > 256 ||
        !number(m + 52, dx) || !number(m + 56, dy) ||
        !read.Word(player_slot, actor) || !actor ||
        !number(std::uint64_t{actor} + 80, x) || !number(std::uint64_t{actor} + 88, z))
        return {};
    float u, v;
    if (width == 256) {
        float world, pixels;
        if (!number(m + 24, world) || world < 1 ||
            !number(m + 40, pixels) || pixels <= 0 || pixels > 256) return {};
        const float inv = 1.f / world;
        u = dx + pixels * (x * inv);
        v = dy + pixels * std::fma(-z, inv, 1.f);
    } else {
        // The 512 map stores independent world and texture spans per axis.
        // Replace the guest's scrolling window, never apply it a second time.
        float world_x, world_z, span_x, span_y;
        if (!number(m + 16, world_x) || world_x < 1 ||
            !number(m + 20, world_z) || world_z < 1 ||
            !number(m + 44, span_x) || span_x <= 0 ||
            !number(m + 48, span_y) || span_y <= 0) return {};
        u = dx + span_x * (x / world_x);
        v = dy + span_y * (1.f - z / world_z);
    }
    const float extent = static_cast<float>(width);
    if (!(u >= 0 && u <= extent && v >= 0 && v <= extent)) return {};
    return minimap_view(static_cast<int>(width), static_cast<int>(u - size * .5f),
                        static_cast<int>(v - size * .5f), static_cast<int>(size));
}

}  // namespace n3::mission

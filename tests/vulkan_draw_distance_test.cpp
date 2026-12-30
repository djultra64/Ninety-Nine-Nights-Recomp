#include "../src/render/vulkan_scene/draw_distance.h"
#include "../src/recomp/fps60/mission_minimap.h"
#include <cassert>
#include <limits>

int main() {
    using n3::mission::minimap_view;
    using n3::mission::minimap_frame;
    constexpr auto check_map = [](int extent, int x, int y, int size) {
        const auto view = minimap_view(extent, x - size / 2, y - size / 2, size);
        const auto src = view.source, dst = view.output;
        if (src.x < 0 || src.y < 0 || src.x + src.width > extent ||
            src.y + src.height > extent || !src.width || src.width != src.height ||
            dst.width != dst.height || src.x > x || src.y > y ||
            src.x + src.width < x || src.y + src.height < y) return false;
        const float ratio = float(dst.width) / src.width;
        const auto close = [](float a, float b) { return a >= b - .51f && a <= b + .51f; };
        const float half = (size % 2) * .5f;
        return close(size * ratio, 180) &&
               close(dst.x + (x + half - src.x) * ratio, 1074) &&
               close(dst.y + (y + half - src.y) * ratio, 212);
    };
    static_assert(check_map(256, 125, 220, 76));  // EV_IN
    static_assert(check_map(256, 41, 190, 153));
    static_assert(check_map(512, 385, 300, 76));
    static_assert(check_map(512, 13, 503, 153));
    static_assert(check_map(512, 256, 256, 192));
    // All 256-map sight diameters from the briefing tables and the 512
    // projection at clamped edges. The live size comes from the game.
    for (int extent : {256, 512}) {
        for (int diameter : {76, 96, 109, 128, 153}) {
            for (int x : {0, extent / 2, extent - 1})
                for (int y : {0, extent / 2, extent - 1})
                    assert(check_map(extent, x, y, diameter));
        }
    }
    struct MapState {
        std::uint32_t extent;
        bool loaded = true;
        bool Word(std::uint64_t address, std::uint32_t& out) const {
            switch (address) {
            case 8: out = loaded ? 0x2000 : 0; break;
            case 0x1000 + 32:
            case 0x1000 + 36: out = extent; break;
            case 0x1000 + 16: out = std::bit_cast<std::uint32_t>(64000.f); break;
            case 0x1000 + 20:
            case 0x1000 + 24: out = std::bit_cast<std::uint32_t>(80000.f); break;
            case 0x1000 + 28: out = std::bit_cast<std::uint32_t>(76.8f); break;
            case 0x1000 + 40: out = std::bit_cast<std::uint32_t>(256.f); break;
            case 0x1000 + 44: out = std::bit_cast<std::uint32_t>(204.8f); break;
            case 0x1000 + 48: out = std::bit_cast<std::uint32_t>(256.f); break;
            case 0x1000 + 52: out = std::bit_cast<std::uint32_t>(extent == 256 ? 25.6f : 153.6f); break;
            case 0x1000 + 56: out = std::bit_cast<std::uint32_t>(extent == 256 ? 0.f : 128.f); break;
            case 0x2000 + 80: out = std::bit_cast<std::uint32_t>(31250.f); break;
            case 0x2000 + 88: out = std::bit_cast<std::uint32_t>(11000.f); break;
            default: return false;
            }
            return true;
        }
    };
    for (unsigned extent : {256u, 512u}) {
        const auto frame = minimap_frame(MapState{extent}, 0x1000, 8);
        const auto offset = extent == 256 ? 0 : 128;
        const auto expected = minimap_view(extent, 87 + offset, 182 + offset, 76);
        assert(frame.source == expected.source && frame.output == expected.output);
        assert(!minimap_frame(MapState{extent, false}, 0x1000, 8).source.width);
    }
    assert(!minimap_frame(MapState{1024}, 0x1000, 8).source.width);
    using n3::vk_scene::DrawDistance;
    constexpr auto original = DrawDistance::for_view(1.f, -1);
    static_assert(original.scale == 1.f && original.bias == 0.f);
    static_assert(DrawDistance::for_view(2.f, 0).scale == 1.f);
    static_assert(DrawDistance::for_view(1.5f, 539).bias == 0.f);
    static_assert(DrawDistance::for_view(std::numeric_limits<float>::quiet_NaN(), -1).scale == 1.f);
    constexpr auto longer = DrawDistance::for_view(1.5f, -1);
    constexpr auto maximum = DrawDistance::for_view(2.f, -1);
    static_assert(longer.far_plane(60000.f) == 90000.f && longer.bias < 0.f);
    static_assert(maximum.far_plane(60000.f) == 120000.f && maximum.bias == -1.f);
    float end = 60000.f, inverse = 1.f / 50000.f;
    maximum.extend_fog(end, inverse);
    assert(end == 120000.f && inverse == 1.f / 100000.f);
    assert((end - 70000.f) * inverse == .5f);
    end = 1000000.f;
    inverse = 1.f;
    maximum.extend_fog(end, inverse);
    assert(end == 1000000.f && inverse == 1.f);
}

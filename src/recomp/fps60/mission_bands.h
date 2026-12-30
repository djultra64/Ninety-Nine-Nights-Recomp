#pragma once

#include <cstdint>

namespace n3::mission {

struct BandRect {
    std::int32_t x, y, width, height;
    constexpr bool operator==(const BandRect&) const = default;
};

constexpr BandRect cover_band(std::uint32_t lr, std::uint32_t pass, BandRect rect) {
    // Only the two solid black quads submitted by 821F2FC8. They can
    // outlive the camera sequence. Extend into the viewport's clip margin
    // before 8227BB40 converts (origin, size) to opposite corners.
    if ((lr != 0x821F3074 && lr != 0x821F30D8) || pass != 1 ||
        rect.width <= 0 || rect.width > 1280 || rect.height <= 0 || rect.height > 720)
        return rect;
    if (rect.x == 0) {
        --rect.x;
        ++rect.width;
    }
    if (rect.y == 0) {
        --rect.y;
        ++rect.height;
    }
    return rect;
}

}  // namespace n3::mission

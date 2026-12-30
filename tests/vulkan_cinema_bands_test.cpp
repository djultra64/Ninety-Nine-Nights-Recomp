#include <initializer_list>
#include "../src/recomp/fps60/mission_bands.h"

using namespace n3::mission;

constexpr bool covers_edges() {
    constexpr BandRect top{0, 0, 1280, 108}, bottom{0, 612, 1280, 108};
    const auto a = cover_band(0x821F3074, 1, top);
    const auto b = cover_band(0x821F30D8, 1, bottom);
    // In half-pixel units a D3D zero-centred draw can begin at +1.
    for (int scale : {1, 2, 3, 4}) {
        if ((2 * a.x + 1) * scale > 0 || (2 * a.y + 1) * scale > 0 ||
            (2 * b.x + 1) * scale > 0) return false;
    }
    return a.y + a.height == 108 && b.y == 612 && b.y + b.height == 720 &&
           a.x + a.width == 1280 && b.x + b.width == 1280 &&
           cover_band(0x821F3AB4, 8, top) == top &&
           cover_band(0x821F3074, 2, top) == top &&
           cover_band(0x821F30D8, 1, {0, 720, 1280, 0}).height == 0 &&
           cover_band(0x821F3074, 1, {0, -15, 1280, 30}).y == -15;
}

static_assert(covers_edges());
int main() {}

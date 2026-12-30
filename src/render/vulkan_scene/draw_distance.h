#pragma once

namespace n3::vk_scene {

// Extend the rendered world only. The simulation, scripted cameras and
// distances for activation, combat and spawning stay in game units.
struct DrawDistance {
    float scale{1.f};
    float bias{};  // -log2(scale), in levels of the material mip chain.

    static constexpr DrawDistance for_view(float requested, int cinema_frame) {
        if (cinema_frame >= 0) return {};
        if (requested == 1.5f) return {1.5f, -.5849625f};
        if (requested == 2.f) return {2.f, -1.f};
        return {};
    }

    constexpr float far_plane(float distance) const { return scale * distance; }

    constexpr void extend_fog(float& end, float& inverse_span) const {
        // Preserve the fog-off sentinel from mission_atmosphere.h.
        if (scale == 1.f || (end == 1'000'000.f && inverse_span == 1.f)) return;
        end *= scale;
        inverse_span /= scale;
    }
};

}  // namespace n3::vk_scene

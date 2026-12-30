#pragma once

#include "fps60/mission_stream.h"
#include "scene.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace n3::vk_scene {

// The guest orders the lights and uses at most five overlapping sources.
// For larger lists, keep that order but reject distant spheres before the
// per-vertex lighting loop. A cell covers all heights in its XZ rectangle.
inline std::size_t write_lights(const mission::LocalLights& bank, Frame& frame,
                                std::span<Mat4> output, std::size_t base) noexcept {
    frame.lighting = {};
    if (!bank.valid || !bank.count || bank.count > max_lights || bank.count > bank.list.size())
        return 0;
    const auto records = (bank.count + 1u) / 2u;
    const bool index = bank.count > 5;
    const auto needed = records + (index ? 1 + light_grid_size * light_grid_size : 0);
    if (output.size() < needed) return 0;
    static_assert(sizeof(mission::PointLight) * 2 == sizeof(Mat4));
    static_assert(sizeof(Mat4) == 64 && light_grid_size == 16 && max_lights <= 512);
    float xmin = 1e9f, xmax = -xmin, zmin = xmin, zmax = -xmin;
    auto lights = std::span(bank.list).first(bank.count);
    for (const auto& light : lights) {
        const auto [x, y, z, radius] = light.position;
        // Reject implausible values before computing a grid index or a
        // squared distance. No invalid source can poison the world colour.
        if (!(std::abs(x) <= 1e8f && std::abs(y) <= 1e8f && std::abs(z) <= 1e8f &&
              radius > 0.f && radius <= 1e8f)) return 0;
        for (float c : light.color) if (!(std::abs(c) <= 65504.f)) return 0;
        xmin = std::min(xmin, x - radius);
        xmax = std::max(xmax, x + radius);
        zmin = std::min(zmin, z - radius);
        zmax = std::max(zmax, z + radius);
    }
    if (bank.count & 1u) output[records - 1] = {};
    std::memcpy(output.data(), lights.data(), lights.size_bytes());
    const auto start = static_cast<std::uint32_t>(max_bones + base);
    frame.lighting = {start, bank.count, 0, 0};
    if (!index) return needed;

    const float dx = light_grid_size / std::max(xmax - xmin, 1.f);
    const float dz = light_grid_size / std::max(zmax - zmin, 1.f);
    auto cell = [](float x) {
        return static_cast<unsigned>(std::clamp(x, 0.f, float(light_grid_size - 1)));
    };
    using Cell = std::array<std::uint32_t, 16>;
    std::array<Cell, light_grid_size * light_grid_size> cells{};
    for (unsigned i = 0; i < lights.size(); ++i) {
        const auto& p = lights[i].position;
        const auto x0 = cell((p[0] - p[3] - xmin) * dx);
        const auto x1 = cell((p[0] + p[3] - xmin) * dx);
        const auto z0 = cell((p[2] - p[3] - zmin) * dz);
        const auto z1 = cell((p[2] + p[3] - zmin) * dz);
        for (unsigned z = z0; z <= z1; ++z)
            for (unsigned x = x0; x <= x1; ++x)
                cells[z * light_grid_size + x][i / 32] |= 1u << (i % 32);
    }
    output[records] = {xmin, zmin, dx, dz};
    // The cell masks are plain bits in the same storage buffer as the
    // matrices. The shader uses floatBitsToUint before any arithmetic.
    std::memcpy(output.data() + records + 1, cells.data(), sizeof(cells));
    frame.lighting[2] = start + records + 1;
    frame.lighting[3] = (bank.count + 31) / 32;
    return needed;
}

}  // namespace n3::vk_scene

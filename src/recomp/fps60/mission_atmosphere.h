#pragma once

#include "mission_projectile.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace n3::mission::detail {

namespace atmosphere_detail {

inline constexpr MapKey kYwIn = map_key("YW_IN");
inline constexpr std::uint32_t kMissionLight = 0x82B59078;
inline constexpr std::uint32_t kActiveSky = 0x825C9804;
inline constexpr std::uint32_t kLightType = 4, kSkyType = 2;
inline constexpr std::uint64_t kSkinTable = 51768;
inline constexpr std::uint32_t kSkinSlots = 3000;

using Words = std::array<std::uint32_t, 4>;
using Colour = std::array<float, 4>;

struct Light {
    std::uint32_t id{}, object{};
    Words direct{}, ambient{};
    std::optional<Words> specular;
    std::optional<std::array<std::uint32_t, 3>> axis;
};

struct Fog {
    std::uint32_t camera{};
    Words depth{}, colour{};
    bool operator==(const Fog&) const = default;
};

struct Sky {
    std::uint32_t id{}, object{}, skin_id{}, skin{}, skin_path{}, model{}, model_path{};
    bool alternate{};
    bool operator==(const Sky&) const = default;
};

struct Sample {
    std::optional<Light> light;
    std::optional<Fog> fog;
    std::optional<Sky> sky;
};

template<class Memory>
std::optional<Light> ReadLight(const Memory& reader, const UnitStep& step) {
    Light sample;
    std::uint32_t type, role;
    if (!reader.Word(kMissionLight, sample.id) ||
        !Resolve(reader, step.objects, sample.id, sample.object)) return {};
    const std::uint64_t object = sample.object;
    if (!reader.Word(object + 12, type) || type != kLightType ||
        !reader.Word(object + 216, role) || role) return {};
    if (!ReadWords(reader, object + 220, sample.direct) ||
        !ReadWords(reader, object + 252, sample.ambient)) return {};
    Words specular;
    if (ReadWords(reader, object + 236, specular)) sample.specular = specular;
    // The third row of its matrix points away from the light. A movie event of
    // type 19 replaces that matrix (8222CFC0, 820F5DE0), and the materials take
    // their light direction from it (8224C9C8).
    std::array<std::uint32_t, 3> axis;
    if (ReadWords(reader, object + 16 + 64u * step.step.bank + 32, axis)) sample.axis = axis;
    return sample;
}

template<class Memory>
std::optional<Fog> ReadFog(const Memory& reader, const UnitStep& step, std::uint64_t camera) {
    Fog sample;
    if (!ResolveProjectileCamera(reader, step, camera, sample.camera)) return {};
    const std::uint64_t object = sample.camera;
    if (!ReadWords(reader, object + 512, sample.depth) ||
        !ReadWords(reader, object + 536, sample.colour)) return {};
    return sample;
}

template<class Memory>
std::optional<Sky> ReadSky(const Memory& reader, const UnitStep& step) {
    Sky sample;
    if (!reader.Word(kActiveSky, sample.id) ||
        !Resolve(reader, step.objects, sample.id, sample.object)) return {};
    const std::uint64_t object = sample.object;
    const std::uint64_t engine = step.step.engine;
    std::uint32_t type;
    Name skin{}, model{};
    if (!reader.Word(object + 12, type) || type != kSkyType ||
        !reader.Word(object + 4, sample.skin_id) || sample.skin_id >= kSkinSlots ||
        !reader.Word(engine + kSkinTable + 4 * sample.skin_id, sample.skin) || !sample.skin ||
        !reader.Word(sample.skin, sample.skin_path) ||
        !ReadAssetName(reader, sample.skin_path, skin)) return {};
    const auto material = name_of(skin);
    sample.alternate = material == "S_VZ_MY0_00.SKIN";
    if (!sample.alternate && material != "S_FR_00.SKIN") return {};

    const auto* expected_model = sample.alternate ? "S_VZ_MY0_00.BM" : "S_FR_00.BM";
    if (!reader.Word(object + 144, sample.model) || !sample.model ||
        !reader.Word(std::uint64_t{sample.model} + 16, sample.model_path) ||
        !ReadAssetName(reader, sample.model_path, model) ||
        name_of(model) != expected_model) return {};
    return sample;
}

template<class Memory>
Sample ReadSample(const Memory& reader, const UnitStep& step, const Scene& scene,
                  MapKey map, std::uint64_t camera) {
    Scene current{};
    Step current_step{};
    std::array<std::uint32_t, 2> registry{};
    if (ReadStep(reader, current_step) != Status::ok || current_step != step.step ||
        !ReadScene(reader, current) || current != scene ||
        !ReadWords(reader, std::uint64_t{step.step.engine} + 66268, registry) ||
        registry[0] != step.objects.count || registry[1] != step.objects.table) return {};

    Sample sample;
    sample.light = ReadLight(reader, step);
    sample.fog = ReadFog(reader, step, camera);
    if (map == kYwIn) sample.sky = ReadSky(reader, step);
    return sample;
}

inline bool Decode(const Words& words, Colour& colour) {
    // Inspect the IEEE-754 exponent before converting, as in ReadFloat.
    // The host may be compiled with fast-math.
    if (std::ranges::any_of(words, [](std::uint32_t word) {
            return (word & 0x7F800000u) == 0x7F800000u;
        })) return false;
    for (std::size_t i = 0; i < words.size(); ++i)
        colour[i] = std::bit_cast<float>(words[i]);
    return true;
}

inline bool InRange(const Colour& rgba, float upper) {
    return std::ranges::all_of(rgba, [upper](float x) { return x >= 0.f && x <= upper; });
}

inline void AcceptLight(const Light& light, Atmosphere& result) {
    Colour direct{}, ambient{};
    if (!Decode(light.direct, direct) || !Decode(light.ambient, ambient) ||
        !InRange(direct, 4.f) || !InRange(ambient, 4.f)) return;
    result.direct = direct;
    result.ambient = ambient;
    result.light_valid = true;
}

inline void AcceptSpecular(const Words& words, Atmosphere& result) {
    Colour colour;
    if (!Decode(words, colour) || !InRange(colour, 4.f)) return;
    result.specular = colour;
    result.specular_valid = true;
}

inline void AcceptSun(const std::array<std::uint32_t, 3>& words, Atmosphere& result) {
    Colour axis{};
    if (!Decode({words[0], words[1], words[2], 0}, axis)) return;
    const float square = axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2];
    if (!(std::abs(square - 1.f) < .02f)) return;
    const float scale = -1.f / std::sqrt(square);
    result.sun = {axis[0] * scale, axis[1] * scale, axis[2] * scale};
    result.sun_valid = true;
}

inline void AcceptFog(const Fog& fog, Atmosphere& result) {
    Colour colour{}, depth{};
    if (!Decode(fog.colour, colour) || !Decode(fog.depth, depth) || !InRange(colour, 1.f))
        return;
    const auto [near_z, far_z, factor_far, inverse] = depth;
    if (near_z <= -.01f || std::abs(far_z) > 1'000'000.f || far_z != factor_far ||
        std::abs(inverse) > 1.f) return;
    const float span = far_z - near_z;
    constexpr float rounding = 4.f * std::numeric_limits<float>::epsilon();
    if (std::abs(span) < 1.f || std::abs(span * inverse - 1.f) > rounding) return;
    result.fog = colour;
    // Some movies turn the fog off with a far plane before the near one. The
    // visibility of the game is then one at any distance beyond both.
    if (span < 0.f) result.fog_depth = {1'000'000.f, 1.f, 0.f, 0.f};
    else result.fog_depth = {factor_far, inverse, 0.f, 0.f};
    result.fog_valid = true;
}

// RC3 8224CA30 writes these two float4 vectors in U's write bank.
using LightVector = std::array<std::uint32_t, 3>;  // Begin, end, capacity end.
inline constexpr std::uint64_t kPointPositions = 22092, kPointColours = 22124;
inline constexpr std::uint32_t kPointStride = 16, kPointCapacity = 400;

struct PointVectors {
    LightVector positions, colours;
    bool operator==(const PointVectors&) const = default;
};

inline bool ValidPointVector(const LightVector& vector) {
    const auto [first, last, limit] = vector;
    if (!first) return !last && !limit;
    return !(first & 3u) && first <= last && last <= limit &&
           (last - first) % kPointStride == 0 && (limit - first) % kPointStride == 0;
}

template<class Memory>
bool ReadPointVectors(const Memory& read, const Step& step, PointVectors& vectors) {
    const auto bank = std::uint64_t{step.engine} + 16u * step.bank;
    return ReadWords(read, bank + kPointPositions + 4, vectors.positions) &&
           ReadWords(read, bank + kPointColours + 4, vectors.colours);
}

}  // namespace atmosphere_detail

// U owns the completed step. These particular fields are not banked, so sample
// again through the same owners before publishing any of them by value.
template<class Memory>
Atmosphere ReadAtmosphere(const Memory& reader, const UnitStep& step, const Scene& scene,
                          MapKey map, std::uint64_t camera) {
    using namespace atmosphere_detail;
    Atmosphere result{};
    if (!map || !scene.map || !scene.loaded || !step.ready ||
        !step.step.engine || !step.objects.table || step.objects.count > kObjectCapacity)
        return result;
    const auto first = ReadSample(reader, step, scene, map, camera);
    const auto second = ReadSample(reader, step, scene, map, camera);
    if (first.light && second.light && first.light->id == second.light->id &&
        first.light->object == second.light->object) {
        if (first.light->direct == second.light->direct &&
            first.light->ambient == second.light->ambient) AcceptLight(*first.light, result);
        if (first.light->specular && first.light->specular == second.light->specular)
            AcceptSpecular(*first.light->specular, result);
        if (first.light->axis && first.light->axis == second.light->axis)
            AcceptSun(*first.light->axis, result);
    }
    if (first.fog && first.fog == second.fog) AcceptFog(*first.fog, result);
    if (first.sky && first.sky == second.sky) {
        result.sky_valid = true;
        result.alternate_sky = first.sky->alternate;
    }
    return result;
}

// Each channel fails by itself. A copy from the last world of the same map
// avoids a flash of the map's default for the banks without that channel.
inline void HoldAtmosphere(const Atmosphere& last, Atmosphere& now) {
    if (!now.light_valid) {
        now.direct = last.direct;
        now.ambient = last.ambient;
        now.light_valid = last.light_valid;
    }
    if (!now.specular_valid) {
        now.specular = last.specular;
        now.specular_valid = last.specular_valid;
    }
    if (!now.sun_valid) {
        now.sun = last.sun;
        now.sun_valid = last.sun_valid;
    }
    if (!now.fog_valid) {
        now.fog = last.fog;
        now.fog_depth = last.fog_depth;
        now.fog_valid = last.fog_valid;
    }
    if (!now.sky_valid) {
        now.alternate_sky = last.alternate_sky;
        now.sky_valid = last.sky_valid;
    }
}

// Only U may read the completed bank here. The caller validates the scene
// around the campaign read. The list has no stable light identity.
template<class Memory>
void ReadPointLights(const Memory& read, const UnitStep& step, LocalLights& output) {
    using namespace atmosphere_detail;
    output.count = 0;
    output.valid = false;
    Step current{};
    if (!step.ready || ReadStep(read, current) != Status::ok || current != step.step) return;

    PointVectors vectors;
    if (!ReadPointVectors(read, current, vectors) || !ValidPointVector(vectors.positions) ||
        !ValidPointVector(vectors.colours)) return;
    const auto positions = vectors.positions[0], positions_end = vectors.positions[1];
    const auto colours = vectors.colours[0], colours_end = vectors.colours[1];
    const auto bytes = positions_end - positions;
    const auto count = bytes / kPointStride;
    if (bytes != colours_end - colours || count > kPointCapacity || count > output.list.size() ||
        (positions < colours_end && colours < positions_end)) return;

    std::uint32_t written = 0;
    for (std::uint64_t offset = 0; offset < bytes; offset += kPointStride) {
        Words words;
        PointLight light;
        if (!ReadWords(read, positions + offset, words) || !Decode(words, light.position) ||
            light.position[3] < 0.f) return;
        if (light.position[3] == 0.f) continue;
        if (!ReadWords(read, colours + offset, words) || !Decode(words, light.color)) return;
        output.list[written++] = light;
    }

    PointVectors after;
    Step last{};
    if (!ReadPointVectors(read, current, after) || after != vectors ||
        ReadStep(read, last) != Status::ok || last != current) return;
    output.count = written;
    output.valid = true;
}

}  // namespace n3::mission::detail

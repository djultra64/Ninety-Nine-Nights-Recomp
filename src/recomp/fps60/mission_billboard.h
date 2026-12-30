#pragma once

// Reconstruction of ParticleNormal world billboards. Authored by djultra64.
#include "mission_particles.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace n3::mission::billboard {

using Float2 = std::array<float, 2>;
using Float3 = std::array<float, 3>;
using Float4 = std::array<float, 4>;
using Matrix = std::array<float, 16>;

struct Program { std::uint32_t technique{}, vertex_bytes{}, pixel_bytes{}; };
struct Camera { Matrix view{}, projection{}; };
struct Vertex20 {
    Float3 velocity{};
    float birth{};
    std::uint16_t corner{};
    std::int16_t spin_sign{};
};
// Decoded inputs from a 44-byte vertex. The prefix vector at +0 is unused.
struct Vertex44 {
    Float3 anchor{}, velocity{};  // World-space triples in 7, linked zero inputs in 15.
    float birth{};
    std::uint16_t corner{};
    std::int16_t spin_sign{};
};
struct Opacity44 {
    Float4 base_rgba{};  // Emitter P+32 before camera attenuation.
    float near_z{}, far_z{};  // Camera C+512/+516, consumed when camera_fade is true.
    bool camera_fade{};
};
struct Range { std::uint32_t first{}, count{}; };
struct Quad {
    Float3 center{};
    Float4 rgba{};
    float side{}, phase{}, duration{}, curve_alpha{}, volume_z{};
    std::array<Float2, 4> offsets{}, uv{};
};

// Register comments describe textured_0. For textured_1 the caller decodes
// c0..3 as world_view, c4..7 as projection, and supplies the world emitter row
// as origin. Spin through volume_cycles start one register earlier.
struct Constants {
    std::array<Float4, 4> projection{}, world_view{};  // c0, c4
    float phase{}, resistance_start{}, resistance{}, duration{}, gravity_accel{};  // c8–c12
    Float4 gravity_vector{}, origin{};  // c13, c14
    float spin_start{}, spin_range{};  // c15, c16
    std::array<float, 21> scale{};  // c17
    std::array<Float4, 21> color{};  // c38
    float particle_scale{};  // c59
    std::array<Float4, 4> offsets{}, uv{};  // c60, c64
    std::array<Float4, 64> spin{};  // c68
    Float4 multiplier{};  // c132
    float volume_cycles{};  // c133.x, ignored on a 2D binding
};

// The caller also verifies the effect, pass, bound programs and resource identity.
inline bool MatchesProgram(Program program) noexcept {
    return (program.technique == 3 && program.vertex_bytes == 696 && program.pixel_bytes == 48) ||
           (program.technique == 11 && program.vertex_bytes == 732 && program.pixel_bytes == 120);
}

inline bool MatchesHistoryProgram44(Program program) noexcept {
    return program.technique == 15 && program.vertex_bytes == 828 && program.pixel_bytes == 120;
}

inline bool MatchesProgram44(Program program) noexcept {
    return (program.technique == 7 && program.vertex_bytes == 792 && program.pixel_bytes == 48) ||
           MatchesHistoryProgram44(program);
}

namespace detail {

inline constexpr std::uint32_t kMaxElements = (std::uint32_t{1} << 16) / 4;
inline constexpr std::array<std::uint16_t, 6> kIndices{0, 1, 2, 2, 1, 3};
inline constexpr float kParameterLimit = 1e6f;
inline constexpr std::array<Float2, 4> kSquare{{{-.5f, .5f}, {.5f, .5f}, {-.5f, -.5f}, {.5f, -.5f}}};
using Double3 = std::array<double, 3>;

inline bool Finite(float value) noexcept {
    return (std::bit_cast<std::uint32_t>(value) & 0x7F800000u) != 0x7F800000u;
}

template <std::size_t N>
bool Finite(const std::array<float, N>& values) noexcept {
    return std::ranges::all_of(values, [](float value) { return Finite(value); });
}

template <std::size_t N>
bool Finite(const std::array<Float4, N>& rows) noexcept {
    return std::ranges::all_of(rows, [](const Float4& row) { return Finite(row); });
}

inline bool Near(float value, float expected) noexcept {
    return std::abs(value - expected) <= 0.0001f * std::max({1.f, std::abs(value), std::abs(expected)});
}

inline Double3 Cross(const Double3& a, const Double3& b) noexcept {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

inline double Dot(const Double3& a, const Double3& b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline float Dot3(const Float4& matrix, const Float3& vector) noexcept {
    return matrix[0] * vector[0] + matrix[1] * vector[1] + matrix[2] * vector[2];
}

inline float Frac(float value) noexcept {
    // The difference rounds to 1 for a value just under an integer, one ulp before the birth
    // of an element for example. FRACT stays below, and so do the indices made from it.
    constexpr float below_one = 0x1.fffffep-1f;
    return std::min(value - std::floor(value), below_one);
}

inline float Mad(float a, float b, float c) noexcept {
    // Rex emits separate multiply and add for Xenos MAD, including before frac.
    const volatile float product = a * b;
    return product + c;
}

inline float Transcendental(float value) noexcept {
    // Match Rex's 21-bit mantissa approximation for EXP and LOG_CLAMP.
    if (!Finite(value)) return value;
    const auto bits = std::bit_cast<std::uint32_t>(value);
    return std::bit_cast<float>((bits + 2u) & ~3u);
}

inline bool InvertView(const Matrix& view, std::array<Double3, 3>& inverse) noexcept {
    const Double3 a{view[0], view[1], view[2]};
    const Double3 b{view[4], view[5], view[6]};
    const Double3 d{view[8], view[9], view[10]};
    inverse = std::array{Cross(b, d), Cross(d, a), Cross(a, b)};
    const double determinant = Dot(a, inverse[0]);
    if (std::abs(determinant) < 1e-6) return false;
    for (auto& row : inverse) {
        for (double& component : row) component /= determinant;
    }
    return true;
}

struct CurveSample {
    float phase, fraction, scale;
    std::size_t knot, angle;
};

inline bool SampleCurve(const Constants& c, float birth, std::int16_t spin_sign, CurveSample& out) noexcept {
    const float phase = Frac(c.phase - birth);
    const float curve = 20.f * phase;
    if (!(curve >= 0.f && curve < 20.f)) return false;
    const auto knot = static_cast<std::size_t>(curve);
    if (!Finite(c.scale[knot]) || !Finite(c.scale[knot + 1]) ||
        !Finite(c.color[knot]) || !Finite(c.color[knot + 1])) return false;
    const float fraction = curve - static_cast<float>(knot);
    const float scale = Mad(c.scale[knot + 1] - c.scale[knot], fraction, c.scale[knot]);

    const float spin = Mad(c.spin_range, phase, c.spin_start) * static_cast<float>(spin_sign);
    const float angle = 64.f * Frac(spin * (1.f / 360.f));
    if (!(angle >= 0.f && angle < 64.f)) return false;
    const auto angle_index = static_cast<std::size_t>(angle);
    if (!Finite(c.spin[angle_index])) return false;
    out = {phase, fraction, scale, knot, angle_index};
    return true;
}

inline bool SampleMotion(const Constants& c, float phase, float gravity_log,
                         float& time, float& gravity_distance) noexcept {
    float motion_phase = phase;
    if (phase > c.resistance_start)
        motion_phase = Mad(-(phase - c.resistance_start), c.resistance, phase);
    time = motion_phase * c.duration;
    if (!Finite(time)) return false;
    const float gravity_exponent = Mad(0.5f, time, 1.f);
    gravity_distance = c.gravity_accel == 0.f && gravity_exponent > 0.f ? 0.f :
        time * Transcendental(std::exp2(gravity_exponent * gravity_log));
    return Finite(gravity_distance);
}

inline bool SetDimensions(const Constants& c, const CurveSample& sample, Quad& result) noexcept {
    const float signed_side = sample.scale * c.particle_scale;
    result.side = std::abs(signed_side);
    if (!Finite(result.side) || result.side >= kParameterLimit) return false;
    result.phase = sample.phase;
    result.volume_z = Frac(sample.phase * c.volume_cycles);
    if (!Finite(result.volume_z)) return false;
    result.duration = c.duration;
    return true;
}

inline bool SetColorAndCorners(const Constants& c, const CurveSample& sample, Quad& result) noexcept {
    const auto& basis = c.spin[sample.angle];
    for (std::size_t i = 0; i < result.rgba.size(); ++i) {
        const float rgba = Mad(c.color[sample.knot + 1][i] - c.color[sample.knot][i],
                               sample.fraction, c.color[sample.knot][i]);
        if (i == 3) result.curve_alpha = rgba;
        result.rgba[i] = rgba * c.multiplier[i];
        const float x = (c.offsets[i][0] * c.particle_scale) * sample.scale;
        const float y = (c.offsets[i][1] * c.particle_scale) * sample.scale;
        result.offsets[i] = {Mad(x, basis[0], y * basis[1]), Mad(x, basis[2], y * basis[3])};
        result.uv[i] = {c.uv[i][0], c.uv[i][1]};
        if (!Finite(result.offsets[i])) return false;
    }
    return Finite(result.rgba);
}

inline bool MatchesColumns(const std::array<Float4, 4>& columns, const Matrix& matrix) noexcept {
    for (std::size_t column = 0; column < 4; ++column) {
        for (std::size_t row = 0; row < 4; ++row) {
            if (columns[column][row] != matrix[4 * row + column]) return false;
        }
    }
    return true;
}

inline bool MatchesOpacity44(const Constants& c, const Opacity44& opacity) noexcept {
    if (!Finite(opacity.base_rgba)) return false;
    if (!opacity.camera_fade) return opacity.base_rgba == c.multiplier;
    for (std::size_t channel = 0; channel < 3; ++channel) {
        if (opacity.base_rgba[channel] != c.multiplier[channel]) return false;
    }
    if (!Finite(opacity.near_z) || !Finite(opacity.far_z) || !(opacity.far_z > opacity.near_z)) return false;
    const auto& z = c.world_view[2];
    // 823B4648 uses a pairwise DP4 on the current emitter row. Keep separate products.
    const volatile float x = c.origin[0] * z[0];
    const volatile float y = c.origin[1] * z[1];
    const volatile float depth = c.origin[2] * z[2];
    // Weapon roots inherit w = 1 +/- a few ulps from the inverted bind matrix.
    const volatile float offset = c.origin[3] * z[3];
    const float emitter_z = (x + y) + (depth + offset);
    const float span = opacity.far_z - opacity.near_z;
    if (!Finite(emitter_z) || !Finite(span) || !(span > 0.f)) return false;
    const float ratio = (opacity.far_z - emitter_z) / span;
    if (!Finite(ratio)) return false;
    const float expected = opacity.base_rgba[3] * std::min(1.f, ratio);
    if (!Finite(expected)) return false;
    const float tolerance = std::min(0.0001f, 8.f * std::numeric_limits<float>::epsilon() *
                                               std::max(1.f, std::abs(expected)));
    return std::abs(c.multiplier[3] - expected) <= tolerance;
}

}  // namespace detail

inline bool DecodeRange(std::uint32_t first_index, std::uint32_t index_count,
                        std::uint32_t element_count, Range& out) noexcept {
    if (element_count > detail::kMaxElements || !index_count ||
        first_index % 6 || index_count % 6) return false;
    const Range range{first_index / 6, index_count / 6};
    if (range.first >= element_count || range.count > element_count - range.first) return false;
    out = range;
    return true;
}

class Prepared {
    friend bool Prepare(Program, const Constants&, const Camera&, Prepared&, EmitterDiagnostics&) noexcept;
    friend bool Evaluate(const Prepared&, std::uint32_t, const std::array<Vertex20, 4>&,
                         const std::array<std::uint16_t, 6>&, Quad&, EmitterDiagnostics&) noexcept;

    Constants constants_{};
    std::array<detail::Double3, 3> view_inverse_{};
    detail::Double3 view_translation_{};
    Float4 gravity_view_{};
    float gravity_log_{};
    bool valid_{};
};

inline bool Prepare(Program program, const Constants& c, const Camera& camera,
                    Prepared& out, EmitterDiagnostics& d) noexcept {
    using namespace detail;
    out.valid_ = false;
    if (!MatchesProgram(program) || !Finite(camera.view) || !Finite(camera.projection) ||
        !Finite(c.projection) || !Finite(c.world_view) ||
        !Finite(Float4{c.phase, c.resistance_start, c.resistance, c.duration}) ||
        !Finite(Float4{c.gravity_accel, c.spin_start, c.spin_range, c.particle_scale}) ||
        !Finite(c.gravity_vector) || !Finite(c.origin) || !Finite(c.offsets) ||
        !Finite(c.uv) || !Finite(c.multiplier)) return false;

    if (c.phase < 0.f || c.phase >= kParameterLimit || c.duration <= 0.f ||
        c.duration >= kParameterLimit || c.gravity_accel < 0.f ||
        std::abs(c.spin_start) >= kParameterLimit || std::abs(c.spin_range) >= kParameterLimit ||
        std::abs(c.particle_scale) >= kParameterLimit) return false;

    bool projection_matches = true, transpose_matches = true;
    for (std::size_t row = 0; row < 4; ++row) {
        for (std::size_t col = 0; col < 4; ++col) {
            projection_matches &= Near(c.projection[row][col], camera.projection[4 * row + col]);
            transpose_matches &= Near(c.projection[row][col], camera.projection[4 * col + row]);
        }
    }
    if (!projection_matches && !transpose_matches) return d.reject(Reject::projection);

    const auto& view = camera.view;
    if (!Near(view[3], 0.f) || !Near(view[7], 0.f) ||
        !Near(view[11], 0.f) || !Near(view[15], 1.f)) return d.reject(Reject::basis);
    std::array<Double3, 3> inverse;
    if (!InvertView(view, inverse)) return d.reject(Reject::basis);

    // Validate the square used to interpret side, keeping the effective XY and UV tables.
    const Float3 gravity{c.gravity_vector[0], c.gravity_vector[1], c.gravity_vector[2]};
    Float4 gravity_view{};
    for (std::size_t i = 0; i < 4; ++i) {
        if (!Near(c.offsets[i][0], kSquare[i][0]) ||
            !Near(c.offsets[i][1], kSquare[i][1])) return d.reject(Reject::corners_xy);
        gravity_view[i] = Mad(c.world_view[i][3], c.gravity_vector[3], Dot3(c.world_view[i], gravity));
    }
    if (!Finite(gravity_view)) return false;

    out.constants_ = c;
    out.view_inverse_ = inverse;
    out.view_translation_ = {view[12], view[13], view[14]};
    out.gravity_view_ = gravity_view;
    out.gravity_log_ = c.gravity_accel == 0.f
        ? -std::numeric_limits<float>::max() : Transcendental(std::log2(c.gravity_accel));
    out.valid_ = true;
    return true;
}

inline bool Evaluate(const Prepared& draw, std::uint32_t element,
                     const std::array<Vertex20, 4>& vertices,
                     const std::array<std::uint16_t, 6>& indices, Quad& out, EmitterDiagnostics& d) noexcept {
    using namespace detail;
    if (!draw.valid_ || element >= kMaxElements) return false;
    for (std::size_t i = 0; i < indices.size(); ++i) {
        if (indices[i] != 4 * element + kIndices[i]) return d.reject(Reject::indices);
    }
    const auto& first = vertices.front();
    if (!Finite(first.velocity) || !Finite(first.birth) ||
        first.birth < 0.f || first.birth >= kParameterLimit ||
        (first.spin_sign != 1 && first.spin_sign != -1)) return d.reject(Reject::vertex_layout);
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto& vertex = vertices[i];
        if (!Finite(vertex.velocity) || !Finite(vertex.birth) || vertex.corner != i ||
            vertex.velocity != first.velocity || vertex.birth != first.birth ||
            vertex.spin_sign != first.spin_sign) return d.reject(Reject::vertex_layout);
    }

    const auto& c = draw.constants_;
    CurveSample sample;
    if (!SampleCurve(c, first.birth, first.spin_sign, sample)) return d.reject(Reject::lifetime);
    float time, gravity_distance;
    if (!SampleMotion(c, sample.phase, draw.gravity_log_, time, gravity_distance)) return d.reject(Reject::placement);

    Float4 view_center{};
    for (std::size_t i = 0; i < 4; ++i) {
        const float moved = Mad(time, Dot3(c.world_view[i], first.velocity), c.origin[i]);
        view_center[i] = Mad(gravity_distance, draw.gravity_view_[i], moved);
    }
    if (!Finite(view_center) || !Near(view_center[3], 1.f)) return d.reject(Reject::origin);

    Quad result;
    const Double3 delta{view_center[0] - draw.view_translation_[0],
                        view_center[1] - draw.view_translation_[1],
                        view_center[2] - draw.view_translation_[2]};
    if (!SetDimensions(c, sample, result)) return d.reject(Reject::dimensions);
    for (std::size_t i = 0; i < result.center.size(); ++i) {
        const double world = Dot(delta, draw.view_inverse_[i]);
        if (std::abs(world) > 1e7) return false;
        result.center[i] = static_cast<float>(world);
    }
    if (!SetColorAndCorners(c, sample, result)) return d.reject(Reject::color);

    out = result;
    return true;
}

class Prepared44 {
    friend bool Prepare(Program, const Constants&, const Camera&, const Opacity44&, Prepared44&, EmitterDiagnostics&) noexcept;
    friend bool Evaluate(const Prepared44&, std::uint32_t, const std::array<Vertex44, 4>&,
                         const std::array<std::uint16_t, 6>&, Quad&, EmitterDiagnostics&) noexcept;

    Constants constants_{};
    std::array<detail::Double3, 3> view_inverse_{};
    detail::Double3 view_translation_{};
    Float3 gravity_view_{};
    float gravity_log_{};
    float inverse_view_w_{1.f};
    bool valid_{};
};

inline bool Prepare(Program program, const Constants& c, const Camera& camera,
                    const Opacity44& opacity, Prepared44& out, EmitterDiagnostics& d) noexcept {
    using namespace detail;
    out.valid_ = false;
    auto& trace = d.prepare44;
    const auto reject = [&](Reject reason, std::uint32_t& count) {
        ++count;
        return d.reject(reason);
    };
    const auto reject_other = [&] {
        ++trace.other;
        return false;
    };
    if (!MatchesProgram44(program) || !Finite(camera.view) || !Finite(camera.projection) ||
        !Finite(c.world_view) || !Finite(c.projection) ||
        !Finite(Float4{c.phase, c.resistance_start, c.resistance, c.duration}) ||
        !Finite(Float4{c.gravity_accel, c.spin_start, c.spin_range, c.particle_scale}) ||
        !Finite(c.gravity_vector) || !Finite(c.origin) || !Finite(c.offsets) || !Finite(c.uv) ||
        !Finite(c.multiplier) || !Finite(c.volume_cycles)) return reject_other();

    if (c.phase < 0.f || c.phase >= kParameterLimit || c.duration <= 0.f ||
        c.duration >= kParameterLimit || c.gravity_accel < 0.f ||
        std::abs(c.resistance_start) >= kParameterLimit || std::abs(c.resistance) >= kParameterLimit ||
        std::abs(c.spin_start) >= kParameterLimit || std::abs(c.spin_range) >= kParameterLimit ||
        std::abs(c.particle_scale) >= kParameterLimit || !Near(c.origin[3], 1.f) ||
        c.gravity_vector[3] != 0.f) return reject_other();

    if (!MatchesColumns(c.projection, camera.projection)) return reject(Reject::projection, trace.projection);
    if (!MatchesColumns(c.world_view, camera.view)) return reject(Reject::basis, trace.view_mismatch);
    const auto& homogeneous = c.world_view[3];
    if (homogeneous[0] != 0.f || homogeneous[1] != 0.f || homogeneous[2] != 0.f)
        return reject(Reject::basis, trace.view_xyz);
    const float view_w = homogeneous[3];
    constexpr float kMaxViewWDelta = 4.f * std::numeric_limits<float>::epsilon();
    if (std::abs(view_w - 1.f) > kMaxViewWDelta) return reject(Reject::basis, trace.view_w);
    if (!MatchesOpacity44(c, opacity)) return reject(Reject::fade_alpha, trace.other);

    for (std::size_t i = 0; i < kSquare.size(); ++i) {
        if (!Near(c.offsets[i][0], kSquare[i][0]) || !Near(c.offsets[i][1], kSquare[i][1]))
            return reject(Reject::corners_xy, trace.other);
    }
    std::array<Double3, 3> inverse;
    if (!InvertView(camera.view, inverse)) return reject(Reject::basis, trace.determinant);
    const Float3 gravity{c.gravity_vector[0], c.gravity_vector[1], c.gravity_vector[2]};
    Float3 gravity_view;
    for (std::size_t i = 0; i < gravity_view.size(); ++i) {
        gravity_view[i] = Dot3(c.world_view[i], gravity);
    }
    if (!Finite(gravity_view)) return reject_other();
    const float gravity_log = c.gravity_accel == 0.f ? -std::numeric_limits<float>::max() :
        Transcendental(std::log2(c.gravity_accel));
    if (!Finite(gravity_log)) return reject_other();

    out.constants_ = c;
    out.view_inverse_ = inverse;
    out.view_translation_ = {camera.view[12], camera.view[13], camera.view[14]};
    out.gravity_view_ = gravity_view;
    out.gravity_log_ = gravity_log;
    out.inverse_view_w_ = 1.f / view_w;
    out.valid_ = true;
    ++trace.prepared;
    trace.normalized += view_w != 1.f;
    return true;
}

inline bool Evaluate(const Prepared44& draw, std::uint32_t element,
                     const std::array<Vertex44, 4>& vertices,
                     const std::array<std::uint16_t, 6>& indices, Quad& out, EmitterDiagnostics& d) noexcept {
    using namespace detail;
    if (!draw.valid_ || element >= kMaxElements) return false;
    for (std::size_t i = 0; i < indices.size(); ++i) {
        if (indices[i] != 4 * element + kIndices[i]) return d.reject(Reject::indices);
    }
    const auto& first = vertices.front();
    if (!Finite(first.birth) || first.birth < 0.f || first.birth >= kParameterLimit ||
        (first.spin_sign != 1 && first.spin_sign != -1)) return d.reject(Reject::vertex_layout);
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto& vertex = vertices[i];
        if (!Finite(vertex.anchor) || !Finite(vertex.velocity) || !Finite(vertex.birth) ||
            vertex.corner != i || vertex.anchor != first.anchor || vertex.velocity != first.velocity ||
            vertex.birth != first.birth || vertex.spin_sign != first.spin_sign) return d.reject(Reject::vertex_layout);
    }

    const auto& c = draw.constants_;
    CurveSample sample;
    if (!SampleCurve(c, first.birth, first.spin_sign, sample)) return d.reject(Reject::lifetime);
    float time, gravity_distance;
    if (!SampleMotion(c, sample.phase, draw.gravity_log_, time, gravity_distance)) return d.reject(Reject::placement);

    // c0..3 represent a homogeneous affine view. Only the anchor receives its translation.
    Float3 view_center;
    for (std::size_t i = 0; i < view_center.size(); ++i) {
        const auto& column = c.world_view[i];
        const float view_anchor = Dot3(column, first.anchor) + column[3];
        const float moved = Mad(time, Dot3(column, first.velocity), view_anchor);
        view_center[i] = Mad(gravity_distance, draw.gravity_view_[i], moved);
    }
    if (!Finite(view_center)) return false;
    // Dividing the view center, translation and linear block by w cancels
    // when recovering the world center. Use their original values here.
    const Double3 delta{view_center[0] - draw.view_translation_[0],
                        view_center[1] - draw.view_translation_[1],
                        view_center[2] - draw.view_translation_[2]};
    Quad result;
    if (!SetDimensions(c, sample, result)) return d.reject(Reject::dimensions);
    for (std::size_t i = 0; i < result.center.size(); ++i) {
        const double world = Dot(delta, draw.view_inverse_[i]);
        if (!(std::abs(world) <= 1e7)) return false;
        result.center[i] = static_cast<float>(world);
    }
    if (!SetColorAndCorners(c, sample, result)) return d.reject(Reject::color);

    // The guest adds these XY offsets before projecting with view W.
    // The presenter projects with view W = 1, so scale the screen-aligned offsets.
    if (draw.inverse_view_w_ != 1.f) {
        result.side *= draw.inverse_view_w_;
        if (result.side >= kParameterLimit) return d.reject(Reject::dimensions);
        for (auto& offset : result.offsets) {
            offset[0] *= draw.inverse_view_w_;
            offset[1] *= draw.inverse_view_w_;
            if (!Finite(offset)) return d.reject(Reject::corners_xy);
        }
    }

    out = result;
    return true;
}

}  // namespace n3::mission::billboard

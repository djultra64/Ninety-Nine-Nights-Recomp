#pragma once

#include "fps60/timeline.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace n3::fps60 {

// Row-major, row vectors. World matrices have translation at 12..14 and
// affine column (0, 0, 0, 1), independent of the instance's auxiliary words.
using Matrix = std::array<float, 16>;

struct Owner {
  uint64_t epoch, generation, object, model, part, pass, lod;
  bool operator==(const Owner&) const = default;
};

struct Pose {
  Owner owner;
  Matrix world;
};

// Interior phases require a matching pair. K uses only the valid current pose.
std::optional<Matrix> Interpolate(const Pose& previous, const Pose& current, const Turn& turn);
// Skinning may include shear or a fixed reflection. These are permitted only
// for a joint with the same owner, map and handedness on the two sides.
std::optional<Matrix> InterpolateJoint(const Pose& previous, const Pose& current, const Turn& turn);
Matrix Multiply(const Matrix& left, const Matrix& right);

// Each installation supplies all three matrices. Generation identifies a
// single camera lifetime. Pass identifies the writer, target and viewport.
struct CameraFrame {
  uint64_t epoch, step, generation, pass;
  Matrix view, projection, combined;
};

enum class CameraIssue : uint32_t {
  None, Phase, Homogeneous, Basis, Scale, Perspective, Layout, Combined,
  History, Projection, Cut, Travel, Translation, Result
};

// Ordinary perspective only. A caller must rule out scripted cuts, identify
// both installations and provide a positive scene depth for an interior view.
std::optional<CameraFrame> InterpolateCamera(const CameraFrame& previous,
                                             const CameraFrame& current, const Turn& turn,
                                             float scene_depth, CameraIssue* issue = nullptr);

// Patch a private console-order record. Failure leaves all 64 bytes intact.
bool PatchInstance(std::span<std::byte, 64> destination, const Matrix& world);

}  // namespace n3::fps60

#include "fps60/pose.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <numbers>
#include <numeric>

namespace n3::fps60 {
namespace {

using Vector = std::array<double, 3>;
using Basis = std::array<Vector, 3>;
using Quaternion = std::array<double, 4>;  // x, y, z, w

struct Frame {
  Basis rotation;
  Vector scale;
};

template <size_t N>
double Dot(const std::array<double, N>& a, const std::array<double, N>& b) {
  return std::inner_product(a.begin(), a.end(), b.begin(), 0.0);
}

Vector Cross(const Vector& x, const Vector& y) {
  return {x[1] * y[2] - x[2] * y[1], x[2] * y[0] - x[0] * y[2],
          x[0] * y[1] - x[1] * y[0]};
}

std::optional<Frame> Decompose(const Matrix& world) {
  if (world[3] != 0 || world[7] != 0 || world[11] != 0 || world[15] != 1) return std::nullopt;
  for (float value : world) {
    if (!std::isfinite(value)) return std::nullopt;
  }

  // With row vectors each row carries its own scale. Test shear after
  // normalization so a small scale cannot hide a non-orthogonal basis.
  constexpr double kMinScale = 1e-6;
  constexpr double kOrthogonalityTolerance = 1e-5;
  Frame frame;
  for (int i = 0; i < 3; ++i) {
    Vector& row = frame.rotation[i];
    row = {world[4 * i], world[4 * i + 1], world[4 * i + 2]};
    frame.scale[i] = std::sqrt(Dot(row, row));
    if (frame.scale[i] <= kMinScale) return std::nullopt;
    for (double& value : row) value /= frame.scale[i];
    for (int j = 0; j < i; ++j) {
      if (std::abs(Dot(row, frame.rotation[j])) > kOrthogonalityTolerance) return std::nullopt;
    }
  }
  const auto& [x, y, z] = frame.rotation;
  if (Dot(Cross(x, y), z) <= 0) return std::nullopt;
  return frame;
}

Quaternion Normalize(Quaternion q) {
  const double length = std::sqrt(Dot(q, q));
  for (double& value : q) value /= length;
  return q;
}

Quaternion Rotation(const Basis& r) {
  // Use a multiple of q with a well-conditioned leading component even at
  // 180 degrees. The antisymmetric terms below follow the row convention.
  const double trace = r[0][0] + r[1][1] + r[2][2];
  if (trace > 0) {
    return Normalize({r[1][2] - r[2][1], r[2][0] - r[0][2], r[0][1] - r[1][0], 1 + trace});
  }
  int i = r[0][0] > r[1][1] ? 0 : 1;
  if (r[2][2] > r[i][i]) i = 2;
  const int j = (i + 1) % 3, k = (i + 2) % 3;
  Quaternion q;
  q[i] = 1 + r[i][i] - r[j][j] - r[k][k];
  q[j] = r[i][j] + r[j][i];
  q[k] = r[i][k] + r[k][i];
  q[3] = r[j][k] - r[k][j];
  return Normalize(q);
}

Quaternion Slerp(const Quaternion& a, Quaternion b, double t) {
  double cosine = Dot(a, b);
  if (cosine < 0) {
    for (double& value : b) value = -value;
    cosine = -cosine;
  }
  // The normalized linear limit also handles coincident rotations.
  double left = 1 - t, right = t;
  if (cosine < 1 - 1e-8) {
    const double angle = std::acos(cosine);
    const double sine = std::sin(angle);
    left = std::sin((1 - t) * angle) / sine;
    right = std::sin(t * angle) / sine;
  }
  Quaternion q;
  for (int i = 0; i < 4; ++i) q[i] = left * a[i] + right * b[i];
  return Normalize(q);
}

Basis Rows(const Quaternion& q) {
  const auto& [x, y, z, w] = q;
  return {{{1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y)},
           {2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x)},
           {2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y)}}};
}

// Row-vector LQ decomposition. Q is always a proper rotation. Keeping any
// reflection in the final signed diagonal avoids a 180-degree flip in slerp.
struct JointFrame {
  Basis lower{};
  Quaternion rotation;
};

std::optional<JointFrame> FactorJoint(const Matrix& a) {
  if (a[3] || a[7] || a[11] || a[15] != 1) return std::nullopt;
  for (float v : a) if (!std::isfinite(v)) return std::nullopt;
  JointFrame f;
  auto& l = f.lower;
  const Vector x{a[0], a[1], a[2]}, y{a[4], a[5], a[6]}, z{a[8], a[9], a[10]};
  Vector u = x, v = y;
  l[0][0] = std::sqrt(Dot(x, x));
  if (l[0][0] <= 1e-6) return std::nullopt;
  for (auto& e : u) e /= l[0][0];
  l[1][0] = Dot(u, y);
  for (size_t j = 0; j < 3; ++j) v[j] -= l[1][0] * u[j];
  l[1][1] = std::sqrt(Dot(v, v));
  if (l[1][1] <= 1e-6 || l[1][1] * l[1][1] < Dot(y, y) * 1e-12) return std::nullopt;
  for (auto& e : v) e /= l[1][1];
  const auto w = Cross(u, v);
  l[2][0] = Dot(u, z);
  l[2][1] = Dot(v, z);
  l[2][2] = Dot(w, z);
  if (std::abs(l[2][2]) <= 1e-6 || l[2][2] * l[2][2] < Dot(z, z) * 1e-12) return std::nullopt;
  f.rotation = Rotation({u, v, w});
  return f;
}

struct CameraPose {
  Vector eye{};
  Quaternion orientation;
  double aspect, fov;
};

std::optional<CameraPose> ReadCamera(const CameraFrame& snapshot, CameraIssue& issue) {
  const auto& v = snapshot.view;
  const auto& p = snapshot.projection;
  // N3 inverts a full float matrix. For an affine camera, w is a cofactor
  // times a reciprocal determinant. The two expansions of the same 3x3
  // determinant round independently (five stages each, sum of absolute
  // terms <= sqrt(3) for unit rows). Allow 2*10u plus 4u for reciprocal
  // refinement and multiplication. The three projective terms stay exact.
  constexpr double u = std::numeric_limits<float>::epsilon() / 2;
  issue = CameraIssue::Homogeneous;
  if (!std::isfinite(v[15]) || std::abs(double(v[15]) - 1) > 24 * u) return std::nullopt;
  Matrix affine = v;
  affine[15] = 1;
  const auto frame = Decompose(affine);
  issue = CameraIssue::Basis;
  if (!frame || !snapshot.epoch || !snapshot.generation || !snapshot.pass) return std::nullopt;
  issue = CameraIssue::Scale;
  for (double scale : frame->scale) {
    if (std::abs(scale - 1) > 1e-5) return std::nullopt;
  }
  // Only a centred perspective with the ordinary near/far mapping. Reject
  // reflection, orthographic, oblique and unrelated projection matrices.
  issue = CameraIssue::Perspective;
  if (!(p[0] > 0 && p[5] > 0 && std::abs(p[11]) == 1 &&
        p[10] * p[11] >= 1 && p[14] < 0)) return std::nullopt;
  for (size_t i = 0; i < 16; ++i) {
    issue = CameraIssue::Layout;
    if (!std::isfinite(p[i]) || !std::isfinite(snapshot.combined[i])) return std::nullopt;
    if (i != 0 && i != 5 && i != 10 && i != 11 && i != 14 && p[i] != 0) return std::nullopt;
    // Consistency check, not a proof of identical arithmetic or provenance.
    double sum = 0, magnitude = 1;
    for (size_t j = 0; j < 4; ++j) {
      const double value = double(v[(i & ~size_t{3}) + j]) * p[4 * j + (i % 4)];
      sum += value;
      magnitude += std::abs(value);
    }
    issue = CameraIssue::Combined;
    if (std::abs(sum - snapshot.combined[i]) > 1e-6 * magnitude) return std::nullopt;
  }
  CameraPose pose{};
  pose.orientation = Rotation(frame->rotation);
  pose.aspect = double(p[5]) / p[0];
  pose.fov = 2 * std::atan2(1.0, double(p[5]));
  // Solve eye * A = -t using the captured linear block. Transposing its
  // normalized rows magnifies small scale/orthogonality errors by |eye|.
  // The rigid checks above keep the determinant positive and near one.
  const Vector x{v[0], v[1], v[2]}, y{v[4], v[5], v[6]}, z{v[8], v[9], v[10]};
  const Vector t{v[12], v[13], v[14]};
  const Vector yz = Cross(y, z);
  const double det = Dot(x, yz);
  pose.eye = {-Dot(t, yz) / det, -Dot(t, Cross(z, x)) / det, -Dot(t, Cross(x, y)) / det};
  issue = CameraIssue::None;
  return pose;
}

}  // namespace

std::optional<Matrix> Interpolate(const Pose& previous, const Pose& current, const Turn& turn) {
  if (turn.numerator == 0 || turn.numerator > turn.denominator) return std::nullopt;
  if (!turn.exact() && previous.owner != current.owner) return std::nullopt;
  const auto to = Decompose(current.world);
  if (!to) return std::nullopt;
  if (turn.exact()) return current.world;
  const auto from = Decompose(previous.world);
  if (!from) return std::nullopt;

  const double t = static_cast<double>(turn.numerator) / turn.denominator;
  const Basis rows = Rows(Slerp(Rotation(from->rotation), Rotation(to->rotation), t));
  Matrix result{};
  for (int i = 0; i < 3; ++i) {
    const double scale = std::lerp(from->scale[i], to->scale[i], t);
    for (int j = 0; j < 3; ++j) {
      const double value = scale * rows[i][j];
      if (std::abs(value) > std::numeric_limits<float>::max()) return std::nullopt;
      result[4 * i + j] = static_cast<float>(value);
    }
    result[12 + i] = static_cast<float>(std::lerp(previous.world[12 + i], current.world[12 + i], t));
  }
  result[15] = 1;
  return result;
}

std::optional<Matrix> InterpolateJoint(const Pose& previous, const Pose& current, const Turn& turn) {
  if (!turn.numerator || turn.numerator > turn.denominator) return std::nullopt;
  const auto to = FactorJoint(current.world);
  if (!to) return std::nullopt;
  if (turn.exact()) return current.world;
  if (previous.owner != current.owner) return std::nullopt;
  const auto from = FactorJoint(previous.world);
  if (!from || std::signbit(from->lower[2][2]) != std::signbit(to->lower[2][2])) return std::nullopt;
  if (previous.world == current.world) return current.world;
  const double t = double(turn.numerator) / turn.denominator;
  const auto q = Rows(Slerp(from->rotation, to->rotation, t));
  Matrix result{};
  for (size_t i = 0; i < 3; ++i) {
    Vector row{};
    for (size_t k = 0; k <= i; ++k) {
      const double scale = std::lerp(from->lower[i][k], to->lower[i][k], t);
      for (size_t j = 0; j < 3; ++j) row[j] += scale * q[k][j];
    }
    for (size_t j = 0; j < 3; ++j) {
      if (std::abs(row[j]) > std::numeric_limits<float>::max()) return std::nullopt;
      result[4*i + j] = float(row[j]);
    }
    result[12+i] = float(std::lerp(previous.world[12+i], current.world[12+i], t));
  }
  result[15] = 1;
  return result;
}

Matrix Multiply(const Matrix& left, const Matrix& right) {
  Matrix result{};
  for (int row = 0; row < 16; row += 4) {
    for (int col = 0; col < 4; ++col) {
      result[row + col] = left[row] * right[col] + left[row + 1] * right[col + 4] +
                          left[row + 2] * right[col + 8] + left[row + 3] * right[col + 12];
    }
  }
  return result;
}

std::optional<CameraFrame> InterpolateCamera(const CameraFrame& previous,
                                             const CameraFrame& current, const Turn& turn,
                                             float scene_depth, CameraIssue* failure) {
  CameraIssue local;
  auto& issue = failure ? *failure : local;
  issue = CameraIssue::Phase;
  if (!turn.numerator || turn.numerator > turn.denominator) return std::nullopt;
  const auto to = ReadCamera(current, issue);
  if (!to) return std::nullopt;
  if (turn.exact()) return current;
  issue = CameraIssue::History;
  if (current.epoch != previous.epoch || current.generation != previous.generation ||
      current.pass != previous.pass || !current.step || current.step - 1 != previous.step ||
      !std::isfinite(scene_depth) || scene_depth <= 0) return std::nullopt;
  issue = CameraIssue::Projection;
  for (size_t i : {10, 11, 14}) {
    if (current.projection[i] != previous.projection[i]) return std::nullopt;
  }
  const auto from = ReadCamera(previous, issue);
  if (!from) return std::nullopt;
  issue = CameraIssue::Cut;
  if (std::abs(to->aspect - from->aspect) > 1e-6 * to->aspect ||
      std::abs(to->fov - from->fov) > std::numbers::pi / 18 ||
      std::abs(Dot(from->orientation, to->orientation)) < std::cos(std::numbers::pi / 12)) {
    return std::nullopt;  // A change over 10 degrees of FOV or 30 degrees of rotation.
  }
  const double t = double(turn.numerator) / turn.denominator;
  Vector eye{}, displacement{};
  for (size_t i = 0; i < 3; ++i) {
    displacement[i] = to->eye[i] - from->eye[i];
    eye[i] = std::lerp(from->eye[i], to->eye[i], t);
  }
  issue = CameraIssue::Travel;
  if (Dot(displacement, displacement) > double(scene_depth) * scene_depth) return std::nullopt;
  issue = CameraIssue::Translation;
  CameraFrame result = current;
  result.view[15] = 1;
  const auto basis = Rows(Slerp(from->orientation, to->orientation, t));
  for (size_t col = 0; col < 3; ++col) {
    double translation = 0;
    for (size_t row = 0; row < 3; ++row) {
      result.view[4 * row + col] = float(basis[row][col]);
      translation -= eye[row] * result.view[4 * row + col];
    }
    if (std::abs(translation) > std::numeric_limits<float>::max()) return std::nullopt;
    result.view[12 + col] = float(translation);
  }
  if (previous.projection != current.projection) {
    const double focal = 1 / std::tan(0.5 * std::lerp(from->fov, to->fov, t));
    result.projection[0] = float(focal / to->aspect);
    result.projection[5] = float(focal);
  }
  result.combined = Multiply(result.view, result.projection);
  if (!ReadCamera(result, issue)) {
    issue = CameraIssue::Result;
    return std::nullopt;
  }
  return result;
}

bool PatchInstance(std::span<std::byte, 64> destination, const Matrix& world) {
  if (!Decompose(world)) return false;
  // D7 §3.5: four rows of three big-endian floats and one untouched word.
  // In particular +60 may carry a per-pass value, even for an affine pose.
  for (int row = 0; row < 16; row += 4) {
    for (int col = 0; col < 3; ++col) {
      auto word = std::bit_cast<uint32_t>(world[row + col]);
      if constexpr (std::endian::native == std::endian::little) word = std::byteswap(word);
      std::memcpy(destination.data() + 4 * (row + col), &word, sizeof(word));
    }
  }
  return true;
}

}  // namespace n3::fps60

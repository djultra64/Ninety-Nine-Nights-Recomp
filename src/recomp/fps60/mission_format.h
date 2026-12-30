#pragma once

// Binary, by-value exchange between the Linux observer and the Vulkan renderer.
// The producer translates guest data. Neither addresses nor GPU resources cross.
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace n3::mission {

static_assert(std::endian::native == std::endian::little);

using Matrix = std::array<float, 16>;

inline constexpr size_t kBody = 75, kHair = 15, kMantle = 87;
inline constexpr uint32_t kHairValid = 1u << 0;
inline constexpr uint32_t kMantleValid = 1u << 1;
inline constexpr uint32_t kCameraValid = 1u << 2;

struct Sample {
  uint32_t serial;
  uint32_t identity;  // Guest handle: generation << 16 | index.
  uint32_t flags;
  float fov;  // Full vertical angle, radians.
  float near_z, far_z;
  float aspect;   // Width / height.
  uint32_t mode;  // 0 perspective. Kept even when the camera is not valid.
  Matrix camera;  // World pose. The view is its inverse.
  Matrix root, hair_root, mantle_root;
  std::array<Matrix, kBody> body;
  std::array<Matrix, kHair> hair;
  std::array<Matrix, kMantle> mantle;
};
static_assert(std::is_trivially_copyable_v<Sample> && std::is_standard_layout_v<Sample>);
static_assert(sizeof(Sample) == 32 + 64 * (4 + kBody + kHair + kMantle));

enum class Status : uint32_t {
  ok = 0,
  unreadable,    // A required guest read failed.
  no_engine,     // The engine is not created.
  bad_bank,      // W is neither 0 nor 1.
  stale_serial,  // Bank W^1 does not belong to the current step.
  no_player,     // No player actor, as in menus and loading.
  bad_handle,    // The actor does not carry the handle of the player.
  not_inphyy,    // The player is another character.
  bad_receiver,  // The actor's graphic object is missing or replaced.
  bad_model,     // The body is not C_LP_KF1.BM.
  bad_skeleton,  // The skeleton is not C_LP_KF1.BA with 75 bones.
  no_pose,       // No camera sees her this step, so U computed no palette.
  not_finite,    // The root or the palette holds a NaN or an infinity.
  changed,       // Bank, serial or player changed during the copy.
};

inline constexpr std::array<char, 8> kMagic{'N','3','V','M','O','0','0','1'};
inline constexpr uint32_t kLimit = 240;  // Bound file size even if the observer is left on.

struct Record {
  std::array<char, 8> magic = kMagic;
  uint64_t time_ns{};
  uint32_t read_ns{};
  Status status{};
  Sample sample{};
};
static_assert(std::is_trivially_copyable_v<Record> && sizeof(Record) == 24 + sizeof(Sample));

}  // namespace n3::mission

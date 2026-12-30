#pragma once

// One by-value snapshot of the player (Inphyy) and her camera, taken by U
// immediately before the ready signal (sub_8252F760 with LR 0x822403BC).
// There U has finished roots, palettes and cloth, has already flipped W, and
// still owns bank W^1. Calling this anywhere else is not supported.
//
// Pure: no IO, no state, no heap, and no guest address in the output.
//
// Memory must provide, both const and returning false on any invalid read:
//   bool Word(uint64_t address, uint32_t& value)      aligned, host order
//   bool Copy(uint64_t address, void* out, size_t n)  raw guest bytes
//
// Matrices are row-major for row vectors, translation in [12..14], with the
// last column forced to (0,0,0,1). For the body and for each cloth piece:
//   world = vertex * palette[j] * root
// Body joints follow C_LP_KF1.BA. Cloth joints follow the union, in order of
// first appearance, of the bone names of the LOD 0 parts of each piece.

#include "mission_format.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>

namespace n3::mission {

namespace detail {

// Globals.
inline constexpr uint32_t kEngine = 0x825E12F0;
inline constexpr uint32_t kGlobalSerial = 0x82B47724;  // Stored per bank by 8224AEA0.
inline constexpr uint32_t kWriteBank = 0x82B47748;     // Flipped at 8224034C.
inline constexpr uint32_t kPlayerHandle = 0x82B5906C;  // Both written by 820ED628.
inline constexpr uint32_t kPlayerActor = 0x82B59070;
inline constexpr uint32_t kPlayerCamera = 0x82B4808C;  // Written by 820ED4D0.

// Installed by the constructor 820A1DA8, reached only for unit type 1002.
inline constexpr uint32_t kInphyyVtable = 0x82041A80;
inline constexpr uint32_t kInphyyType = 1002;

inline constexpr uint32_t kCameraObject = 3;  // Object +12, set by 82257318.
inline constexpr uint32_t kClothObject = 6;   // Object +12, tested by 8226B814.

// Not game limits: they only stop a walk over a corrupt vector.
inline constexpr uint32_t kVectorWords = 1u << 16;
inline constexpr uint32_t kNameBytes = 260;

struct Step {
  uint32_t engine, bank, serial, handle, actor;
  bool operator==(const Step&) const = default;
};

struct Objects {
  uint32_t table, count;
};

template <class Memory>
Status ReadStep(const Memory& read, Step& step) {
  uint32_t next, global;
  if (!read.Word(kEngine, step.engine) || !read.Word(kWriteBank, next) ||
      !read.Word(kGlobalSerial, global)) return Status::unreadable;
  if (!step.engine) return Status::no_engine;
  if (next > 1) return Status::bad_bank;
  step.bank = next ^ 1u;
  if (!read.Word(uint64_t{step.engine} + 20392 + 4 * step.bank, step.serial) ||
      !read.Word(kPlayerHandle, step.handle) || !read.Word(kPlayerActor, step.actor)) {
    return Status::unreadable;
  }
  // 8224AEA0 copies the global into the bank on every pass before ready.
  return step.serial == global ? Status::ok : Status::stale_serial;
}

// A script can recreate the player's squad while the global pair keeps naming
// the old actor. ResolvePlayer finds the live one at ready and leaves it here
// for the captures of the next update, as long as the pair stays the same.
struct PlayerStandIn {
  uint32_t stale, handle, actor;
};
inline thread_local PlayerStandIn player_stand_in{};

template <class Memory>
bool ReadPlayerPair(const Memory& read, uint32_t& handle, uint32_t& actor) {
  if (!read.Word(kPlayerHandle, handle) || !read.Word(kPlayerActor, actor)) return false;
  if (player_stand_in.handle && handle == player_stand_in.stale) {
    handle = player_stand_in.handle;
    actor = player_stand_in.actor;
  }
  return handle && actor;
}

// The engine resolves an ID as table[id] after 0 <= id < count (8224AC98),
// and stores that same ID in the object at +8.
template <class Memory>
bool Resolve(const Memory& read, const Objects& objects, uint32_t id, uint32_t& object) {
  uint32_t own;
  return id < objects.count && read.Word(uint64_t{objects.table} + 4 * uint64_t{id}, object) &&
         object && read.Word(uint64_t{object} + 8, own) && own == id;
}

constexpr char Upper(char c) { return c >= 'a' && c <= 'z' ? char(c - 'a' + 'A') : c; }

// Compares what follows the last backslash, like 8224E3B8 and 8224E6F0.
// Never reads into the next page: the string may end just before it.
template <class Memory>
bool Named(const Memory& read, uint64_t address, std::string_view expected) {
  std::array<char, 64> chunk;
  size_t matched = 0;
  bool same = true;
  if (!address) return false;
  for (uint32_t done = 0; done < kNameBytes;) {
    const auto size = std::min({size_t{kNameBytes - done}, chunk.size(),
                                size_t(4096 - ((address + done) & 4095))});
    if (!read.Copy(address + done, chunk.data(), size)) return false;
    for (size_t i = 0; i < size; ++i) {
      const char c = chunk[i];
      if (!c) return same && matched == expected.size();
      if (c == '\\') {
        matched = 0;
        same = true;
      } else {
        same = same && matched < expected.size() && Upper(c) == expected[matched];
        ++matched;
      }
    }
    done += uint32_t(size);
  }
  return false;
}

template <class Memory>
bool ReadFloat(const Memory& read, uint64_t address, float& value) {
  uint32_t word;
  // Check the guest word before the conversion. The host can be built with
  // -ffast-math, which assumes a float parameter was already finite.
  if (!read.Word(address, word) || (word & 0x7F800000u) == 0x7F800000u) return false;
  value = std::bit_cast<float>(word);
  return true;
}

// No renderer accepts a value this large. The words are compared as integers
// because the host may be built with fast-math.
inline constexpr float kMatrixLimit = 1e6f;

// Copies big-endian matrices. The last column is not data: it is replaced
// without being judged. finite covers the twelve affine values of each one,
// which are also below kMatrixLimit.
template <class Memory>
bool ReadMatrices(const Memory& read, uint64_t address, Matrix* out, size_t count, bool& finite) {
  finite = true;
  if (!read.Copy(address, out, count * sizeof(Matrix))) return false;
  for (size_t m = 0; m < count; ++m) {
    std::array<uint32_t, 16> words;
    std::memcpy(words.data(), &out[m], sizeof(words));
    for (size_t i = 0; i < words.size(); ++i) {
      if (i % 4 == 3) {
        words[i] = i == 15 ? std::bit_cast<uint32_t>(1.0f) : 0;
      } else {
        words[i] = std::byteswap(words[i]);
        finite = finite && (words[i] & 0x7FFFFFFFu) < std::bit_cast<uint32_t>(kMatrixLimit);
      }
    }
    std::memcpy(&out[m], words.data(), sizeof(words));
  }
  return true;
}

// Root and palette of one object in one bank.
template <class Memory>
Status ReadPose(const Memory& read, uint32_t object, uint32_t bank, Matrix& root,
                Matrix* palette, size_t count) {
  uint32_t source;
  bool finite_root, finite_palette;
  if (!read.Word(uint64_t{object} + 376 + 4 * bank, source)) return Status::unreadable;
  if (!source) return Status::no_pose;
  if (!ReadMatrices(read, uint64_t{object} + 16 + 64 * bank, &root, 1, finite_root) ||
      !ReadMatrices(read, source, palette, count, finite_palette)) return Status::unreadable;
  return finite_root && finite_palette ? Status::ok : Status::not_finite;
}

template <class Memory>
bool Contains(const Memory& read, uint64_t vector, uint32_t id) {
  uint32_t first, last;
  if (!read.Word(vector + 4, first) || !read.Word(vector + 8, last) || !first ||
      last < first || (last - first) % 4 || (last - first) / 4 > kVectorWords) return false;
  std::array<uint32_t, 64> chunk;
  const uint32_t wanted = std::byteswap(id);
  for (uint32_t left = (last - first) / 4; left;) {
    const auto size = std::min<uint32_t>(left, uint32_t(chunk.size()));
    if (!read.Copy(first, chunk.data(), size * sizeof(uint32_t))) return false;
    if (std::find(chunk.begin(), chunk.begin() + size, wanted) != chunk.begin() + size) return true;
    first += size * uint32_t(sizeof(uint32_t));
    left -= size;
  }
  return false;
}

// A palette pointer survives a step in which the object was culled, while its
// per-bank pool is reused. 8224AF78 appends the ID to one of these two lists
// of a camera only after the palette of this step exists, and D empties them
// (82257A00) before U gets the bank back.
template <class Memory>
bool Posed(const Memory& read, const Objects& objects, const Step& step, uint32_t id) {
  uint32_t first, last;
  if (!read.Word(uint64_t{step.engine} + 20412, first) ||
      !read.Word(uint64_t{step.engine} + 20416, last) || !first || last < first ||
      (last - first) % 4 || (last - first) / 4 > kVectorWords) return false;
  for (uint64_t at = first; at < last; at += 4) {
    uint32_t camera_id, camera;
    if (!read.Word(at, camera_id)) return false;
    if (!Resolve(read, objects, camera_id, camera)) continue;
    if (Contains(read, uint64_t{camera} + 560 + 16 * step.bank, id) ||
        Contains(read, uint64_t{camera} + 592 + 16 * step.bank, id)) return true;
  }
  return false;
}

// Hair and mantle are separate cloth objects listed by the actor (820940D0).
template <class Memory>
bool ReadCloth(const Memory& read, const Objects& objects, const Step& step,
               std::string_view name, Matrix& root, Matrix* palette, size_t count) {
  uint32_t first, last;
  if (!read.Word(uint64_t{step.actor} + 440, first) ||
      !read.Word(uint64_t{step.actor} + 444, last) || !first || last < first ||
      (last - first) % 12 || (last - first) / 4 > kVectorWords) return false;
  for (uint64_t at = first; at < last; at += 12) {
    uint32_t id, object, type, model, file, serial, begin, end;
    if (!read.Word(at, id)) return false;
    if (!Resolve(read, objects, id, object) || !read.Word(uint64_t{object} + 12, type) ||
        type != kClothObject || !read.Word(uint64_t{object} + 144, model) || !model ||
        !read.Word(uint64_t{model} + 16, file) || !Named(read, file, name)) continue;
    // 82269C90 stamps the bank serial when it queues the piece for 8226B788.
    return read.Word(uint64_t{object} + 1384, serial) && serial == step.serial &&
           read.Word(uint64_t{object} + 964, begin) && read.Word(uint64_t{object} + 968, end) &&
           begin && end >= begin && end - begin == 4 * count &&
           ReadPose(read, object, step.bank, root, palette, count) == Status::ok;
  }
  return false;
}

// Hair and mantle of Inphyy. Optional: a failed one leaves zeros, never half
// a copy.
template <class Memory>
void ReadInphyyCloth(const Memory& read, const Objects& objects, const Step& step, Sample& out) {
  if (ReadCloth(read, objects, step, "C_LP_KF1_HAIR.BM", out.hair_root, out.hair.data(), kHair)) {
    out.flags |= kHairValid;
  } else {
    out.hair_root = {};
    out.hair = {};
  }
  if (ReadCloth(read, objects, step, "C_LP_KF1_MANTLE.BM", out.mantle_root, out.mantle.data(),
                kMantle)) {
    out.flags |= kMantleValid;
  } else {
    out.mantle_root = {};
    out.mantle = {};
  }
}

// Lens and pose of a resolved graphics object, which must be a camera.
template <class Memory>
bool ReadLens(const Memory& read, const Step& step, uint32_t camera, Sample& out) {
  uint32_t type, mode, width, height;
  bool finite;
  if (!read.Word(uint64_t{camera} + 12, type) || type != kCameraObject ||
      !read.Word(uint64_t{camera} + 216, mode)) return false;
  out.mode = mode;
  // Mode 1 is orthographic and needs an extent that Sample does not carry.
  if (mode) return false;
  // +272 is not read: only D writes the aspect there. It is the quotient of
  // these two viewport integers (82257690), which U sets up in 822578E8.
  if (!read.Word(uint64_t{camera} + 256, width) || !read.Word(uint64_t{camera} + 260, height) ||
      !ReadFloat(read, uint64_t{camera} + 292 + 4 * step.bank, out.fov) ||
      !ReadFloat(read, uint64_t{camera} + 284, out.near_z) ||
      !ReadFloat(read, uint64_t{camera} + 288, out.far_z) ||
      !ReadMatrices(read, uint64_t{camera} + 16 + 64 * step.bank, &out.camera, 1, finite) ||
      !finite || !width || !height || width > INT32_MAX || height > INT32_MAX) return false;
  out.aspect = float(width) / float(height);
  // What a perspective needs to exist, and a pose to have an inverse.
  if (!(out.fov > 0) ||
      !(out.fov < 3.14159265f) || !(out.near_z > 0) || !(out.far_z > out.near_z)) return false;
  const auto& m = out.camera;
  const double determinant =
      double(m[0]) * (double(m[5]) * m[10] - double(m[6]) * m[9]) -
      double(m[1]) * (double(m[4]) * m[10] - double(m[6]) * m[8]) +
      double(m[2]) * (double(m[4]) * m[9] - double(m[5]) * m[8]);
  return determinant != 0;
}

template <class Memory>
bool ReadCamera(const Memory& read, const Objects& objects, const Step& step, Sample& out,
                uint64_t* identity = nullptr) {
  uint32_t owner, id, camera;
  if (!read.Word(kPlayerCamera, owner) || !owner || !read.Word(uint64_t{owner} + 16, id) ||
      !Resolve(read, objects, id, camera) || !ReadLens(read, step, camera, out)) return false;
  if (identity) *identity = (uint64_t{owner} << 32) | id;
  return true;
}

template <class Memory>
Status Read(const Memory& read, Sample& out, uint64_t* camera = nullptr) {
  Step step{};
  if (const auto status = ReadStep(read, step); status != Status::ok) return status;
  if (!step.handle || !step.actor) return Status::no_player;

  // The game's own test for "this actor is the player" (8209EA04).
  uint32_t handle, self, vtable, type, id;
  if (!read.Word(uint64_t{step.actor} + 164, handle) ||
      !read.Word(uint64_t{step.actor} + 168, self) || !read.Word(step.actor, vtable) ||
      !read.Word(uint64_t{step.actor} + 1104, type) ||
      !read.Word(uint64_t{step.actor} + 16, id)) return Status::unreadable;
  if (handle != step.handle || self != step.actor) return Status::bad_handle;
  if (vtable != kInphyyVtable || type != kInphyyType) return Status::not_inphyy;

  Objects objects;
  if (!read.Word(uint64_t{step.engine} + 66268, objects.count) ||
      !read.Word(uint64_t{step.engine} + 66272, objects.table)) return Status::unreadable;
  uint32_t object, model, file, skeleton, bones;
  if (!objects.table || objects.count > INT32_MAX || !Resolve(read, objects, id, object)) {
    return Status::bad_receiver;
  }
  if (!read.Word(uint64_t{object} + 144, model) || !read.Word(uint64_t{object} + 220, skeleton)) {
    return Status::unreadable;
  }
  if (!model || !read.Word(uint64_t{model} + 16, file) || !Named(read, file, "C_LP_KF1.BM")) {
    return Status::bad_model;
  }
  if (!skeleton || !read.Word(uint64_t{skeleton} + 12, bones) || bones != kBody ||
      !Named(read, uint64_t{skeleton} + 28, "C_LP_KF1.BA")) return Status::bad_skeleton;

  if (!Posed(read, objects, step, id)) return Status::no_pose;
  if (const auto status = ReadPose(read, object, step.bank, out.root, out.body.data(), kBody);
      status != Status::ok) return status;

  ReadInphyyCloth(read, objects, step, out);
  if (ReadCamera(read, objects, step, out, camera)) {
    out.flags |= kCameraValid;
  } else {
    out.fov = out.near_z = out.far_z = out.aspect = 0;
    out.camera = {};
  }

  Step after{};
  if (ReadStep(read, after) != Status::ok || after != step) return Status::changed;
  out.serial = step.serial;
  out.identity = step.handle;
  return Status::ok;
}

}  // namespace detail

// On anything but ok, out is all zeros.
template <class Memory>
[[nodiscard]] Status read_sample(const Memory& reader, Sample& out, uint64_t* camera = nullptr) {
  out = {};
  const auto status = detail::Read(reader, out, camera);
  if (status != Status::ok) out = {};
  return status;
}

}  // namespace n3::mission

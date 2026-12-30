#pragma once

// The sword trail signal of the player (Inphyy) for the current clip, taken by
// U at the same point as mission_sample.h and nowhere else (sub_8252F760 with
// LR 0x822403BC, before ready), after her pose was accepted. Same Memory
// contract. Pure: no IO, no state, no heap, and no guest address in the output.
//
// The game evaluates one signal of type 13 (SHOW_TRAIL) right after advancing
// the cursor (82080158, 82097D00, 8209CCF8). It emits a segment while
//   start <= cursor < start + duration
// Running, walking and most reactions have no such signal. The actor's own
// flag at +652 is not used: it survives a cancel into a clip without one.

#include "mission_sample.h"

namespace n3::mission {

// The parameters below were read. Not set when the clip has no trail signal.
inline constexpr uint32_t kTrailValid = 1u << 0;
// The cursor is in the window and the game has what it needs to emit.
inline constexpr uint32_t kTrailActive = 1u << 1;
// The game skips the clip and its signals this step (actor +244), so the
// cursor stands still. Never active.
inline constexpr uint32_t kTrailHeld = 1u << 2;
// Active, and the weapon in hand is C_LP_KF_W3.BM. Its two local points are
// only right with this flag.
inline constexpr uint32_t kTrailSwordW3 = 1u << 3;

struct TrailSignal {
  uint32_t flags;
  uint32_t clip;      // Index shared by C_LP_KF.AS, .INFO and C_LP_KF1.BA.
  uint32_t signal;    // Position in the clip's list. With clip, names the signal.
  uint32_t kind;      // Texture: 0, 1, 2 for Inphyy_SwordTrail01, 02, 03.
  float cursor;       // Clip frame of this step.
  uint32_t start;     // Clip frames.
  uint32_t duration;  // Clip frames.
  uint32_t life;      // Of each segment, in steps of 25 ms. Never 0.
  std::array<float, 3> rgb;  // 0 to 1. Black is legitimate, not "no trail".
  float length;  // Added past the tip, along base to tip. Model units.
  float reach;   // The actor's own bonus (+776). See read_trail.
};
static_assert(std::is_trivially_copyable_v<TrailSignal> &&
              std::is_standard_layout_v<TrailSignal> && sizeof(TrailSignal) == 52);

enum class TrailStatus : uint32_t {
  active = 0,
  // Normal. Nothing to emit in this step.
  inactive,    // The clip has the signal, but the cursor is out, or it is held.
  no_signal,   // This clip never shows a trail. Only clip and cursor are set.
  no_clip,     // The actor plays nothing.
  no_emitter,  // In the window, but the actor has no trail object.
  no_weapon,   // In the window, but without a weapon that has both points.
  // Failures. The output is all zeros. None of them invalidates the scene.
  unreadable,     // A required guest read failed.
  no_step,        // No engine, or bank W^1 is not of this step.
  no_player,      // The player is missing, replaced, or not Inphyy.
  bad_animation,  // The clip, its cursor or its signal list make no sense.
  bad_signal,     // A trail parameter is missing or out of range.
  bad_weapon,     // The weapon slot or its graphic object make no sense.
  changed,        // Bank, serial or player changed during the read.
};

constexpr bool trail_failed(TrailStatus status) { return status >= TrailStatus::unreadable; }

namespace detail {

inline constexpr uint32_t kTrailType = 13;
// Not game limits: they only stop a walk over corrupt data.
inline constexpr uint32_t kMaxClips = 4096, kMaxSignals = 1024, kMaxParameters = 64;
inline constexpr uint32_t kMaxFrames = 1u << 16;
inline constexpr int32_t kMaxLength = 10000;

constexpr bool TrailLength(uint32_t word) {
  const auto value = static_cast<int32_t>(word);
  return value >= -kMaxLength && value <= kMaxLength;
}

// The game's own test for "this actor is the player", and the class of Inphyy.
template <class Memory>
TrailStatus CheckInphyy(const Memory& read, const Step& step) {
  const uint64_t actor = step.actor;
  uint32_t handle, self, vtable, type;
  if (!read.Word(actor + 164, handle) || !read.Word(actor + 168, self) ||
      !read.Word(actor, vtable) || !read.Word(actor + 1104, type)) return TrailStatus::unreadable;
  return handle == step.handle && self == step.actor && vtable == kInphyyVtable &&
                 type == kInphyyType ? TrailStatus::active : TrailStatus::no_player;
}

// From the slot in hand (+468) of the weapon list (+452, 24 bytes each) to its
// model, as 8209C788 does. Active means found. The path at model +16 comes from
// 8224E3B8, the same loader that names the body.
template <class Memory>
TrailStatus ReadWeaponModel(const Memory& read, const Step& step, uint32_t& model,
                            uint32_t& file) {
  uint32_t slot, first, last, id, object;
  Objects objects;
  if (!read.Word(uint64_t{step.actor} + 468, slot)) return TrailStatus::unreadable;
  if (slot == UINT32_MAX) return TrailStatus::no_weapon;
  if (!read.Word(uint64_t{step.actor} + 456, first) ||
      !read.Word(uint64_t{step.actor} + 460, last)) return TrailStatus::unreadable;
  if (!first || last < first || slot >= (last - first) / 24) return TrailStatus::bad_weapon;
  if (!read.Word(uint64_t{first} + 24 * uint64_t{slot} + 4, id) ||
      !read.Word(uint64_t{step.engine} + 66268, objects.count) ||
      !read.Word(uint64_t{step.engine} + 66272, objects.table)) return TrailStatus::unreadable;
  if (id >> 28) return TrailStatus::no_weapon;
  if (!objects.table || objects.count > INT32_MAX || !Resolve(read, objects, id, object)) {
    return TrailStatus::bad_weapon;
  }
  if (!read.Word(uint64_t{object} + 144, model)) return TrailStatus::unreadable;
  if (!model) return TrailStatus::bad_weapon;
  return read.Word(uint64_t{model} + 16, file) ? TrailStatus::active : TrailStatus::unreadable;
}

// 1 to 8 for C_LP_KF_W1.BM to C_LP_KF_W8.BM, or 0.
template <class Memory>
uint32_t WeaponNumber(const Memory& read, uint32_t file) {
  std::array<char, 13> name{'C', '_', 'L', 'P', '_', 'K', 'F', '_', 'W', '0', '.', 'B', 'M'};
  for (uint32_t number = 1; number <= 8; ++number) {
    name[9] = char('0' + number);
    if (Named(read, file, {name.data(), name.size()})) return number;
  }
  return 0;
}

// The tests of 8209C788 before it takes the two points.
template <class Memory>
TrailStatus ReadTrailWeapon(const Memory& read, const Step& step, uint32_t& flags) {
  uint32_t model, file, points;
  if (const auto status = ReadWeaponModel(read, step, model, file);
      status != TrailStatus::active) return status;
  if (!read.Word(uint64_t{model} + 88, points)) return TrailStatus::unreadable;
  if (points < 2) return TrailStatus::no_weapon;
  if (WeaponNumber(read, file) == 3) flags |= kTrailSwordW3;
  return TrailStatus::active;
}

constexpr bool TrailGuestRange(uint64_t address, uint64_t size) {
  constexpr uint64_t end = uint64_t{1} << 32;
  return address && address < end && size <= end - address;
}

struct TrailClipEvents {
  uint32_t table, count, list, held;
};

// Read only the current clip and its event list. The caller owns the Step guard.
template <bool Campaign = false, class Memory>
TrailStatus ReadTrailClip(const Memory& read, uint64_t actor, TrailSignal& out,
                          TrailClipEvents& events) {
  uint32_t cursor, clips, groups;
  if (!read.Word(actor + 192, out.clip)) return TrailStatus::unreadable;
  if (out.clip == UINT32_MAX) {
    out.clip = 0;
    return TrailStatus::no_clip;
  }
  if (!read.Word(actor + 196, cursor) || !read.Word(actor + 244, events.held) ||
      !read.Word(actor + 312, events.table)) return TrailStatus::unreadable;
  // Judged as a word. With -ffast-math, Clang assumes that a float argument is
  // never a NaN or an infinity, and Finite(float) becomes always true.
  if ((cursor & 0x7F800000u) == 0x7F800000u || !events.table) return TrailStatus::bad_animation;
  out.cursor = std::bit_cast<float>(cursor);
  if constexpr (Campaign) {
    if (!TrailGuestRange(events.table, 24)) return TrailStatus::bad_animation;
  }
  if (!read.Word(uint64_t{events.table} + 4, clips) ||
      !read.Word(uint64_t{events.table} + 8, groups)) return TrailStatus::unreadable;
  if (clips > kMaxClips || out.clip >= clips || !groups) return TrailStatus::bad_animation;
  const uint64_t group = uint64_t{groups} + 12 * uint64_t{out.clip};
  if constexpr (Campaign) {
    if (!TrailGuestRange(group, 12)) return TrailStatus::bad_animation;
  }
  if (!read.Word(group + 4, events.count) ||
      !read.Word(group + 8, events.list)) return TrailStatus::unreadable;
  if (events.count > kMaxSignals || (events.count && !events.list))
    return TrailStatus::bad_animation;
  if constexpr (Campaign) {
    if (events.count && !TrailGuestRange(events.list, 20 * uint64_t{events.count}))
      return TrailStatus::bad_animation;
  }
  return TrailStatus::active;
}

template <size_t N>
bool DecodeTrailParameters(const std::array<uint32_t, N>& words, uint32_t reach, TrailSignal& out) {
  static_assert(N >= 8);
  if (out.start > kMaxFrames || words[0] > kMaxFrames || words[1] > 255 || words[2] > 255 ||
      words[3] > 255 || !words[4] || words[4] > kMaxFrames || !TrailLength(words[6]) ||
      !TrailLength(reach)) return false;
  out.duration = words[0];
  for (size_t i = 0; i < 3; ++i) out.rgb[i] = float(words[i + 1]) / 255.0f;
  out.life = words[4];
  out.length = float(static_cast<int32_t>(words[6]));
  out.kind = words[7];
  out.reach = float(static_cast<int32_t>(reach));
  out.flags = kTrailValid;
  return true;
}

template <class Memory>
TrailStatus ReadTrail(const Memory& read, const Step& step, TrailSignal& out) {
  const uint64_t actor = step.actor;
  if (const auto status = CheckInphyy(read, step); status != TrailStatus::active) return status;
  TrailClipEvents events;
  if (const auto status = ReadTrailClip(read, actor, out, events);
      status != TrailStatus::active) return status;

  // C_LP_KF.AS has at most one per clip, so the first is the only one.
  uint64_t at = events.list;
  uint32_t kind = 0;
  for (; out.signal < events.count; ++out.signal, at += 20) {
    if (!read.Word(at + 4, kind)) return TrailStatus::unreadable;
    if (kind == kTrailType) break;
  }
  if (out.signal == events.count) {
    out.signal = 0;
    return TrailStatus::no_signal;
  }

  // signalid.txt: Length, Color R, G, B, LifeTime, first matrix, Add Length,
  // Kind of Trail, Weapon Bone, Weapon Group. The last two are always 0.
  std::array<uint32_t, 8> words;
  uint32_t size, params, reach;
  if (!read.Word(at, out.start) || !read.Word(at + 12, size) || !read.Word(at + 16, params) ||
      !read.Word(actor + 776, reach)) return TrailStatus::unreadable;
  if (size < words.size() || size > kMaxParameters || !params) return TrailStatus::bad_signal;
  if (!read.Copy(params, words.data(), sizeof(words))) return TrailStatus::unreadable;
  for (auto& word : words) word = std::byteswap(word);
  if (words[7] > 2 || !DecodeTrailParameters(words, reach, out))
    return TrailStatus::bad_signal;

  if (events.held) {
    out.flags |= kTrailHeld;
    return TrailStatus::inactive;
  }
  if (out.cursor < float(out.start) || out.cursor >= float(out.start + out.duration)) {
    return TrailStatus::inactive;
  }
  uint32_t emitter;
  if (!read.Word(actor + 644, emitter)) return TrailStatus::unreadable;
  if (emitter == UINT32_MAX) return TrailStatus::no_emitter;
  const auto status = ReadTrailWeapon(read, step, out.flags);
  if (status == TrailStatus::active) out.flags |= kTrailActive;
  return status;
}

// 0 when it cannot be told, or when the hand is empty, as after she drops the
// sword (82095CD8).
template <class Memory>
uint32_t ReadWeapon(const Memory& read, const Step& step) {
  uint32_t model, file;
  return CheckInphyy(read, step) == TrailStatus::active &&
                 ReadWeaponModel(read, step, model, file) == TrailStatus::active
             ? WeaponNumber(read, file) : 0;
}

}  // namespace detail

// The game extends the tip of this step by length + reach, and the leading tip
// of the same segment (clip frame + 1) by length alone.
template <class Memory>
[[nodiscard]] TrailStatus read_trail(const Memory& reader, TrailSignal& out) {
  using namespace detail;
  out = {};
  Step step{}, after{};
  if (const auto status = ReadStep(reader, step); status != Status::ok) {
    return status == Status::unreadable ? TrailStatus::unreadable : TrailStatus::no_step;
  }
  if (!step.handle || !step.actor) return TrailStatus::no_player;
  auto status = ReadTrail(reader, step, out);
  if (!trail_failed(status) && (ReadStep(reader, after) != Status::ok || after != step)) {
    status = TrailStatus::changed;
  }
  if (trail_failed(status)) out = {};
  return status;
}

// The sword in hand in this step, with or without a trail: 1 to 8 for
// C_LP_KF_W1.BM to C_LP_KF_W8.BM, or 0. Same place and same contract as read_trail, but
// independent from it.
template <class Memory>
[[nodiscard]] uint32_t read_weapon(const Memory& reader) {
  using namespace detail;
  Step step{}, after{};
  if (ReadStep(reader, step) != Status::ok || !step.handle || !step.actor) return 0;
  const auto number = ReadWeapon(reader, step);
  return ReadStep(reader, after) == Status::ok && after == step ? number : 0;
}

}  // namespace n3::mission

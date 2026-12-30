#pragma once

// By-value roots and bones of soldiers, taken by U
// at the same point as mission_sample.h and nowhere else (sub_8252F760 with LR
// 0x822403BC, before ready). Same Memory contract, same matrix convention:
//   world = vertex * palette[j] * root
//
// Once per step: begin_units, read_unit for each soldier, end_units. If
// end_units is not ok, drop the whole batch. UnitStep and UnitRef hold guest
// addresses: they live on the stack of that call and are never stored or sent.
// UnitPose and the palette hold none.
//
// The roster establishes squad membership. The reader verifies the actor and
// its graphics object against the expected unit before copying matrices.

#include "mission_campaign.h"
#include "mission_sample.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace n3::mission {

// The root was published this step. True also for a soldier out of camera.
inline constexpr uint32_t kUnitRootValid = 1u << 0;
// U computed the bones this step. False out of camera, and also in camera when
// the engine replaced the body by its far billboard (8229E898).
inline constexpr uint32_t kUnitPaletteValid = 1u << 1;
// The game is updating the actor.
inline constexpr uint32_t kUnitActive = 1u << 2;
// The game counts the unit as dead. The body stays in the scene, with a root
// and bones, while it falls and lies: this is not a reason to hide it.
inline constexpr uint32_t kUnitDead = 1u << 3;

struct UnitRef {
  uint32_t actor;   // Guest pointer, only for the duration of the call.
  uint32_t handle;  // Generation << 16 | index.
  uint32_t kind;    // Row of CHARDATA.SOX, counted from zero.
};

enum class JobCheck : uint32_t { none, role, selected, original, skin, confirmed };

struct UnitMismatch {
  uint32_t actor_class{}, joints{};
  std::uint32_t object{};  // Verified drawable body address, temporary within U.
  const UnitSpec* spec{};  // Reuse the catalogue lookup when matching a SKIN.
  bool replacing{};
  JobCheck job{};
};

struct UnitPose {
  uint32_t serial;    // Same step as Sample::serial.
  uint32_t identity;  // The handle.
  uint32_t kind;
  uint32_t flags;
  uint32_t joints;  // Matrices in the unit's complete palette.
  Matrix root;      // Zeros unless root_valid.
};

constexpr bool root_valid(const UnitPose& pose) { return pose.flags & kUnitRootValid; }
constexpr bool palette_valid(const UnitPose& pose) { return pose.flags & kUnitPaletteValid; }

enum class UnitStatus : uint32_t {
  ok = 0,
  unreadable,        // A required guest read failed.
  no_step,           // No engine, no bank of this step, or begin_units failed.
  unsupported_kind, // The active scene has no specification for this kind.
  gone,              // The handle no longer belongs to that actor.
  wrong_kind,        // The actor is of another kind or class.
  bad_object,        // The graphic object is missing or replaced.
  bad_skeleton,      // Not the BA, or not the bone count, of its kind.
  short_palette,     // The span has fewer than joints matrices.
  not_finite,        // The root or a bone holds a NaN or an infinity.
  changed,           // The step changed since begin_units.
};

namespace detail {

inline constexpr uint32_t kActorsFirst = 0x82B4807C;  // {handle, actor, refs}, by index.
inline constexpr uint32_t kActorsLast = 0x82B48080;
inline constexpr uint32_t kObjectCapacity = 30000;  // Set by the constructor 82249B00.

struct UnitKind {
  uint32_t kind, actor_class, joints;
  std::string_view skeleton;
};

// The rows of CHARDATA.SOX active when VF_IN starts. The class is what the
// constructor leaves at +300.
inline constexpr std::array<UnitKind, 4> kUnitKinds{{
    {7, 0, 24, "C_LS_HS.BA"},   // C_LS_SL1_OH, soldiers and guards.
    {85, 0, 24, "C_LS_HS.BA"},  // C_LS_SL_EX1_OH, soldiers.
    {13, 3, 24, "C_LS_HA.BA"},  // C_LS_SL4_AR, archers.
    {35, 6, 91, "C_LN_FR.BA"},  // C_LN_FR, leader.
}};

struct ObjectSet {
  std::array<uint64_t, (kObjectCapacity + 63) / 64> bits;
  void Add(uint32_t id) {
    if (id < kObjectCapacity) bits[id / 64] |= uint64_t{1} << id % 64;
  }
  bool Has(uint32_t id) const { return id < kObjectCapacity && bits[id / 64] >> id % 64 & 1; }
};

// Adds every ID of a guest vector {?, first, last}. False if it is corrupt.
template <class Memory>
bool AddAll(const Memory& read, uint64_t vector, ObjectSet& set) {
  uint32_t first, last;
  if (!read.Word(vector + 4, first) || !read.Word(vector + 8, last) || last < first ||
      (last - first) % 4 || (last - first) / 4 > kVectorWords || (!first && last)) return false;
  std::array<uint32_t, 256> chunk;
  for (uint32_t left = (last - first) / 4; left;) {
    const auto size = std::min<uint32_t>(left, uint32_t(chunk.size()));
    if (!read.Copy(first, chunk.data(), size * sizeof(uint32_t))) return false;
    for (uint32_t i = 0; i < size; ++i) set.Add(std::byteswap(chunk[i]));
    first += size * uint32_t(sizeof(uint32_t));
    left -= size;
  }
  return true;
}

template <class Memory>
bool ReadByte(const Memory& read, uint64_t address, bool& value) {
  uint8_t byte;
  if (!read.Copy(address, &byte, 1)) return false;
  value = byte != 0;
  return true;
}

// 8226E330 leaves an object with +160 to the pass that applies +164. With
// +161 the value lasts one draw, and the draw thread may be resetting it.
template <class Memory>
float ReadOpacity(const Memory& read, uint64_t object) {
  bool fading, passing;
  float opacity;
  return ReadByte(read, object + 160, fading) && fading && ReadByte(read, object + 161, passing) &&
         !passing && ReadFloat(read, object + 164, opacity) ? std::clamp(opacity, 0.f, 1.f) : 1.f;
}

// The game's own predicate, virtual slot 29: 8209E590 for classes 0 and 3, and
// 820AB240 for the leader, who can be down (+1104 == 1) without being dead.
template <class Memory>
bool ReadDead(const Memory& read, uint64_t actor, uint32_t actor_class, bool& dead) {
  uint32_t state = 0, count;
  if (actor_class == 6 && !read.Word(actor + 1104, state)) return false;
  if (!state) return ReadByte(read, actor + 716, dead);
  if (state == 2) {
    if (!read.Word(actor + 1108, count)) return false;
    dead = count != 0;
  } else {
    dead = state != 1;
  }
  return true;
}

}  // namespace detail

// About 8 KB. Which objects have a root and which have bones in this step.
struct UnitStep {
  bool ready;
  detail::Step step;
  detail::Objects objects;
  uint32_t actors, actor_count;
  detail::ObjectSet published, posed;
  bool partial;  // Some camera list is missing from posed. Absence proves nothing.
};

// A failure past the step check leaves step, objects and whatever was read,
// with ready unset. An unreadable list of one camera is only marked partial.
template <class Memory>
[[nodiscard]] UnitStatus begin_units(const Memory& reader, UnitStep& out) {
  using namespace detail;
  out = {};
  out.partial = true;
  if (const auto status = ReadStep(reader, out.step); status != Status::ok) {
    return status == Status::unreadable ? UnitStatus::unreadable : UnitStatus::no_step;
  }
  const uint64_t engine = out.step.engine;
  uint32_t last;
  if (!reader.Word(engine + 66268, out.objects.count) ||
      !reader.Word(engine + 66272, out.objects.table) || !reader.Word(kActorsFirst, out.actors) ||
      !reader.Word(kActorsLast, last)) return UnitStatus::unreadable;
  if (!out.objects.table || out.objects.count > kObjectCapacity || !out.actors ||
      last < out.actors) return UnitStatus::no_step;
  out.actor_count = (last - out.actors) / 12;

  // 8224AC98 writes the root of the bank and appends the ID here, seen or not.
  // D empties the list (8224C268) before U gets the bank back.
  if (!AddAll(reader, engine + 20428 + 16 * out.step.bank, out.published)) {
    return UnitStatus::unreadable;
  }
  // The same two lists of each camera as Posed().
  uint32_t camera_first, camera_last;
  if (!reader.Word(engine + 20412, camera_first) || !reader.Word(engine + 20416, camera_last) ||
      camera_last < camera_first || (camera_last - camera_first) % 4 ||
      (camera_last - camera_first) / 4 > kVectorWords) return UnitStatus::unreadable;
  bool complete = true;
  for (uint64_t at = camera_first; at < camera_last; at += 4) {
    uint32_t id, camera;
    if (!reader.Word(at, id)) {
      complete = false;
      continue;
    }
    if (!Resolve(reader, out.objects, id, camera)) continue;
    complete &= AddAll(reader, uint64_t{camera} + 560 + 16 * out.step.bank, out.posed);
    complete &= AddAll(reader, uint64_t{camera} + 592 + 16 * out.step.bank, out.posed);
  }
  out.partial = !complete;
  out.ready = true;
  return UnitStatus::ok;
}

namespace detail {

inline constexpr uint32_t kCatapultKind = 32;
inline constexpr uint32_t kCatapultClass = 4;
inline constexpr uint32_t kCatapultWreckKind = kBrokenCatapult;
inline constexpr uint32_t kCatapultWreckJoints = 14;
inline constexpr std::string_view kCatapultWreckModel = "C_DS_CAT_BR.BM";

template <class Memory>
UnitStatus ReadCatapultWreck(const Memory& read, const UnitStep& units, const UnitRef& unit,
                             uint64_t actor, uint32_t id, UnitPose& out,
                             std::span<Matrix> palette, UnitMismatch& details) {
  if (id >= units.objects.count) return UnitStatus::bad_object;

  bool active, dead;
  if (!ReadByte(read, actor + 160, active) || !ReadByte(read, actor + 716, dead)) {
    return UnitStatus::unreadable;
  }
  out.serial = units.step.serial;
  out.identity = unit.handle;
  out.kind = kCatapultWreckKind;
  if (active) out.flags |= kUnitActive;
  if (dead) out.flags |= kUnitDead;

  // Without a current root there is no drawable receiver to resolve.
  if (!units.published.Has(id)) return UnitStatus::ok;
  // 8208DE98 fades it out from step 800 of its death to step 920, when
  // 82094CE8 retires the actor. It never falls through to the intact body.
  uint32_t fallen;
  if (!read.Word(actor + 704, fallen)) return UnitStatus::unreadable;
  if (static_cast<int32_t>(fallen) >= 920) return UnitStatus::ok;
  uint32_t object, type, model, file;
  if (!Resolve(read, units.objects, id, object)) return UnitStatus::bad_object;
  const uint64_t receiver = object;
  if (!read.Word(receiver + 12, type)) return UnitStatus::unreadable;
  if (type != kClothObject) return UnitStatus::bad_object;
  if (!read.Word(receiver + 144, model)) return UnitStatus::unreadable;
  if (!model) return UnitStatus::bad_object;
  if (!read.Word(uint64_t{model} + 16, file)) return UnitStatus::unreadable;
  if (!Named(read, file, kCatapultWreckModel)) return UnitStatus::bad_object;

  uint32_t serial, first, last;
  if (!read.Word(receiver + 1384, serial) || !read.Word(receiver + 964, first) ||
      !read.Word(receiver + 968, last)) return UnitStatus::unreadable;
  if (serial != units.step.serial) return UnitStatus::changed;
  if (!first || last < first || (last - first) % sizeof(uint32_t)) return UnitStatus::bad_skeleton;
  details.joints = (last - first) / sizeof(uint32_t);
  if (details.joints != kCatapultWreckJoints) return UnitStatus::bad_skeleton;
  if (palette.size() < kCatapultWreckJoints) return UnitStatus::short_palette;

  // The physics job already writes the matrices in BM joint order.
  const auto status = ReadPose(read, object, units.step.bank, out.root,
                               palette.data(), kCatapultWreckJoints);
  if (status == Status::unreadable) return UnitStatus::unreadable;
  if (status == Status::not_finite) return UnitStatus::not_finite;
  if (status != Status::ok) return UnitStatus::bad_object;

  uint32_t replacement;
  if (!read.Word(actor + 1412, replacement) ||
      !read.Word(receiver + 1384, serial)) return UnitStatus::unreadable;
  if (replacement != id || serial != units.step.serial) return UnitStatus::changed;
  out.flags |= kUnitRootValid | kUnitPaletteValid;
  out.joints = kCatapultWreckJoints;
  details.object = object;
  return UnitStatus::ok;
}

// The second job has its own graphics object. 820A6228 builds it with
// the same SKIN and records both IDs. 820A6570 swaps +16 when changing
// jobs. The original object can be absent from the camera's draw list.
template <class Memory>
JobCheck CheckSecondJob(const Memory& read, const UnitStep& step, uint64_t actor, uint32_t id,
                        uint32_t object, const UnitKind& expected) {
  uint8_t selected;
  uint32_t owner, active, original_id, original, skeleton, count;
  if (!read.Word(actor + 260, owner) || owner != actor ||
      !read.Copy(actor + 264, &selected, 1) || selected != 1 ||
      !read.Word(actor + 284, active) || active != id) return JobCheck::selected;
  if (!read.Word(actor + 288, original_id) || original_id == active ||
      !Resolve(read, step.objects, original_id, original) ||
      !read.Word(uint64_t{original} + 220, skeleton) || !skeleton ||
      !read.Word(uint64_t{skeleton} + 12, count) || count != expected.joints ||
      !Named(read, uint64_t{skeleton} + 28, expected.skeleton)) return JobCheck::original;
  uint32_t skin, worn;
  if (!read.Word(uint64_t{original} + 4, skin) || skin >= 3000 ||
      !read.Word(uint64_t{object} + 4, worn) || worn != skin) return JobCheck::skin;
  return JobCheck::confirmed;
}

template <bool Campaign, class Memory>
UnitStatus ReadUnit(const Memory& read, const UnitStep& unit_step, const UnitRef& unit,
                    UnitKind expected, uint32_t roster_object, uint32_t roster_squad,
                    UnitPose& out, std::span<Matrix> palette, UnitMismatch* mismatch = nullptr,
                    const Profile* profile = nullptr) {
  if (!unit_step.ready) return UnitStatus::no_step;
  if constexpr (!Campaign) {
    if (palette.size() < expected.joints) return UnitStatus::short_palette;
  }

  // The registry goes first (82080780): only then is the pointer worth reading.
  const uint32_t index = unit.handle & 0xFFFF;
  if (index >= unit_step.actor_count || (!Campaign && !unit.actor)) return UnitStatus::gone;
  const uint64_t entry = uint64_t{unit_step.actors} + 12 * uint64_t{index};
  uint32_t handle, self;
  if (!read.Word(entry, handle) || !read.Word(entry + 4, self)) return UnitStatus::unreadable;
  if (handle != unit.handle || !self || (!Campaign && self != unit.actor)) return UnitStatus::gone;
  const uint64_t actor = self;
  if (!read.Word(actor + 164, handle) || !read.Word(actor + 168, self)) {
    return UnitStatus::unreadable;
  }
  if (handle != unit.handle || self != actor) return UnitStatus::gone;
  uint32_t kind{}, id{};
  if constexpr (Campaign) {
    uint32_t owner;
    if (!read.Word(actor + 820, owner)) return UnitStatus::unreadable;
    if (owner != roster_squad) return UnitStatus::gone;
    if (!read.Word(actor + 304, kind)) return UnitStatus::unreadable;
    if (unit.kind == kCatapultKind) {
      if (const auto* wreck = profile->unit(kCatapultWreckKind)) {
        const auto* base = profile->unit(kCatapultKind);
        if (!base || !wreck->rig || wreck->rig == base->rig ||
            wreck->joints != kCatapultWreckJoints || name_of(wreck->skeleton) != kCatapultWreckModel) {
          return UnitStatus::bad_skeleton;
        }

        uint32_t actor_class;
        if (!read.Word(actor + 300, actor_class)) return UnitStatus::unreadable;
        mismatch->actor_class = actor_class;
        if (kind != unit.kind || actor_class != kCatapultClass || base->actor_class != actor_class ||
            wreck->actor_class != actor_class) return UnitStatus::wrong_kind;

        uint32_t replacement;
        if (!read.Word(actor + 1412, replacement)) return UnitStatus::unreadable;
        if (replacement != UINT32_MAX) {
          mismatch->replacing = true;
          mismatch->spec = wreck;
          return ReadCatapultWreck(read, unit_step, unit, actor, replacement, out, palette, *mismatch);
        }
      }
    }
    if (!read.Word(actor + 16, id)) return UnitStatus::unreadable;
    if (id != roster_object) return UnitStatus::bad_object;
    if (!unit_step.published.Has(id)) {
      if (kind != unit.kind) return UnitStatus::wrong_kind;
      // A valid actor may exist before its graphic object or rig is ready.
      bool active;
      if (!ReadByte(read, actor + 160, active)) return UnitStatus::unreadable;
      out.serial = unit_step.step.serial;
      out.identity = unit.handle;
      out.kind = unit.kind;
      if (active) out.flags |= kUnitActive;
      return UnitStatus::ok;
    }
    if (unit.kind >= 0x40000000u) return UnitStatus::unsupported_kind;
    const auto* spec = profile->unit(unit.kind);
    if (!spec) return UnitStatus::unsupported_kind;
    mismatch->spec = spec;
    expected = {spec->kind, spec->actor_class, spec->joints, name_of(spec->skeleton)};
  }

  uint32_t actor_class, object, skeleton, joints;
  if ((!Campaign && !read.Word(actor + 304, kind)) || !read.Word(actor + 300, actor_class) ||
      (!Campaign && !read.Word(actor + 16, id))) return UnitStatus::unreadable;
  if constexpr (Campaign) mismatch->actor_class = actor_class;
  if (kind != unit.kind || kind != expected.kind) return UnitStatus::wrong_kind;

  // Hero NPCs share the runtime class and store the CHARDATA class as a subtype.
  const bool hero = Campaign && expected.actor_class >= 1001 && expected.actor_class <= 1007;
  if ((!Campaign || expected.actor_class != UINT32_MAX) &&
      actor_class != (hero ? 1000u : expected.actor_class)) return UnitStatus::wrong_kind;
  if constexpr (Campaign) {
    if (hero) {
      uint32_t subtype;
      if (!read.Word(actor + 1104, subtype)) return UnitStatus::unreadable;
      if (subtype != expected.actor_class) return UnitStatus::wrong_kind;
    }
  }
  if (!Resolve(read, unit_step.objects, id, object)) return UnitStatus::bad_object;

  // The unit is identified. Its root and state stay valid if the rig or the
  // palette fails below, so that the caller can still place it.
  const bool known_death_test = expected.actor_class != UINT32_MAX &&
                                (actor_class == 0 || actor_class == 3 || actor_class == 6);
  bool active, dead = false;
  if (!ReadByte(read, actor + 160, active) ||
      ((!Campaign || known_death_test) && !ReadDead(read, actor, actor_class, dead))) {
    return UnitStatus::unreadable;
  }
  const uint32_t bank = unit_step.step.bank;
  bool finite;
  if (unit_step.published.Has(id)) {
    if (!ReadMatrices(read, uint64_t{object} + 16 + 64 * bank, &out.root, 1, finite)) {
      return UnitStatus::unreadable;
    }
    if (!finite) return UnitStatus::not_finite;
    out.flags |= kUnitRootValid;
  }
  if (active) out.flags |= kUnitActive;
  if (dead) out.flags |= kUnitDead;
  out.serial = unit_step.step.serial;
  out.identity = unit.handle;
  out.kind = kind;

  if (!read.Word(uint64_t{object} + 220, skeleton)) return UnitStatus::unreadable;
  if (!skeleton || !expected.joints || expected.skeleton.empty() ||
      !read.Word(uint64_t{skeleton} + 12, joints)) return UnitStatus::bad_skeleton;
  if constexpr (Campaign) mismatch->joints = joints;
  if (joints != expected.joints ||
      !Named(read, uint64_t{skeleton} + 28, expected.skeleton)) {
    if constexpr (!Campaign) {
      return UnitStatus::bad_skeleton;
    } else {
      // A job switch can replace the active BA without changing the actor's
      // CHARDATA index. The catalogue verifies each role against both rows.
      // Only the matching rig can select the alternate wardrobe and palette.
      const auto job = std::find_if(kSecondJobs.begin(), kSecondJobs.end(), [&](const auto& change) {
        return kind == change.source && actor_class == change.actor_class;
      });
      if (job == kSecondJobs.end()) return UnitStatus::bad_skeleton;
      mismatch->job = JobCheck::role;
      const auto role = kFirstJobModel + static_cast<uint32_t>(job - kSecondJobs.begin());
      const auto* alternate = profile->unit(role);
      if (!alternate || alternate->actor_class != actor_class || joints != alternate->joints ||
          !Named(read, uint64_t{skeleton} + 28, name_of(alternate->skeleton)))
        return UnitStatus::bad_skeleton;
      mismatch->job = CheckSecondJob(read, unit_step, actor, id, object, expected);
      if (mismatch->job != JobCheck::confirmed) return UnitStatus::bad_skeleton;
      kind = role;
      mismatch->spec = alternate;
    }
  }

  // The pointer may lead to a palette shared by several soldiers: hence a copy.
  if (unit_step.posed.Has(id) && (!Campaign || root_valid(out))) {
    if (palette.size() < joints) return UnitStatus::short_palette;
    uint32_t source;
    if (!read.Word(uint64_t{object} + 376 + 4 * bank, source) || !source ||
        !ReadMatrices(read, source, palette.data(), joints, finite)) return UnitStatus::unreadable;
    if (!finite) return UnitStatus::not_finite;
    out.flags |= kUnitPaletteValid;
  }
  out.kind = kind;
  out.joints = joints;
  if constexpr (Campaign) mismatch->object = object;
  return UnitStatus::ok;
}

}  // namespace detail

// ok means the soldier was identified: look at root_valid and palette_valid
// before using either. On anything but ok, out is all zeros. The palette is
// zeros unless palette_valid.
template <class Memory>
[[nodiscard]] UnitStatus read_unit(const Memory& reader, const UnitStep& step, const UnitRef& unit,
                                   UnitPose& out, std::span<Matrix> palette) {
  out = {};
  const auto expected = std::find_if(detail::kUnitKinds.begin(), detail::kUnitKinds.end(),
                                     [&](const detail::UnitKind& k) { return k.kind == unit.kind; });
  const auto status = !step.ready ? UnitStatus::no_step :
      expected == detail::kUnitKinds.end() ? UnitStatus::unsupported_kind :
      detail::ReadUnit<false>(reader, step, unit, *expected, 0, 0, out, palette);
  if (status != UnitStatus::ok) out = {};
  if (!palette_valid(out)) std::fill(palette.begin(), palette.end(), Matrix{});
  return status;
}

// Resolve from the complete handle again so the campaign roster can leave guest
// pointers out of its reusable storage. Only a drawable pose consumes palette space.
// Unlike read_unit, a failure can still return a pose with a valid root and no
// joints: the unit was identified, and only its rig or its palette is wrong.
template <class Memory>
[[nodiscard]] UnitStatus read_campaign_unit(const Memory& reader, const UnitStep& step,
                                            const Profile& profile, uint32_t handle, uint32_t kind,
                                            uint32_t squad, uint32_t object, UnitPose& out,
                                            std::span<Matrix> remaining, UnitMismatch& mismatch) {
  out = {};
  mismatch = {};
  const auto status = detail::ReadUnit<true>(reader, step, {0, handle, kind}, {},
                                             object, squad, out, remaining, &mismatch, &profile);
  if (status != UnitStatus::ok && !root_valid(out)) out = {};
  return status;
}

template <class Memory>
[[nodiscard]] UnitStatus end_units(const Memory& reader, const UnitStep& step) {
  detail::Step after{};
  if (!step.ready) return UnitStatus::no_step;
  return detail::ReadStep(reader, after) == Status::ok && after == step.step ? UnitStatus::ok
                                                                              : UnitStatus::changed;
}

}  // namespace n3::mission

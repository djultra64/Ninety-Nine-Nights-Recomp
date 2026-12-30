#pragma once

// Identities of the units that the mission holds, read by walking its state at
// the same point of U as mission_sample.h, and only there. It adds no hooks.
//
// No IO or heap. The legacy reader returns a transient guest actor pointer.
// The campaign reader returns only IDs and handles in the roster. The Memory
// contract is the one in mission_sample.h.
//
// A squad names its group only by the ID of the BSMAP record, and squads that
// were not made from a record hold garbage there. The game also keeps in each
// squad a copy of the record from +24 on (82130870). An authored group requires
// exactly one matching record in guest memory: 820ED8F0 edits the records in
// place before creating squads. Campaign reinforcements without a row use
// the live squad-table index after validating their owner and actor.

#include "mission_unit.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace n3::mission {

struct RosterEntry {
  uint32_t group;   // BSMAP row, or group count plus a scripted squad's handle index.
  uint32_t slot;    // 0 is the leader if the group has one. Never compacted.
  uint32_t actor;   // Transient guest address.
  uint32_t handle;  // Generation << 16 | index. Unique only within one mission.
  uint32_t kind;    // Zero-based CHARDATA row.
  uint32_t object;  // Graphic object ID, not resolved. May be missing.
  uint32_t active;  // The actor's own active byte, 0 or 1.
  uint32_t squad{}; // Full owner handle, including its generation.
};

enum class RosterStatus : uint32_t {
  ok = 0,
  no_step,     // ReadStep failed. Roster::step says why.
  no_mission,  // No mission is loaded.
  unreadable,  // A required guest read failed.
  bad_groups,  // The vector of BSMAP records is malformed.
  bad_squads,  // The vector of squads or a handle table is malformed.
  full,        // The output is too small.
  changed,     // The step or the mission changed during the walk.
};

struct Roster {
  uint32_t count;       // Entries written, by ascending group and slot.
  uint32_t serial;      // Same serial as Sample.
  uint32_t simulation;  // Advances only in steps that update the actors.
  uint32_t groups;      // Records in the BSMAP.
  uint32_t squads;      // Squads matched to a group.
  uint32_t foreign;     // Squads without a record: the player's, map objects, scripted ones.
  uint32_t ambiguous;   // Matches that were not one to one. The campaign keys them by squad.
  uint32_t rejected;    // Squads and actors dropped by a failed check.
  Status step;
  bool halted;          // U is skipping the update of actors and squads.
  uint32_t outside;     // Uncatalogued actors with evidence of a published body.
  uint32_t outside_kind;  // Kind of the first of them.
  uint32_t omitted;     // Drawable actors that did not fit in the output.
};

namespace detail {

inline constexpr uint32_t kSceneMap = 0x82B59054;
inline constexpr uint32_t kSceneManager = 0x82B5905C;
inline constexpr uint32_t kSceneLoaded = 0x82B5907C;   // Byte set last by 820EB110.
inline constexpr uint32_t kActorTable = 0x82B48070;
inline constexpr uint32_t kSquadTable = 0x82B4819C;
inline constexpr uint32_t kMissionName = 0x82B5B5F0;
inline constexpr uint32_t kSimulation = 0x82B47740;
inline constexpr uint32_t kHalted = 0x82B58FE4;        // Byte tested by the loop at 8223FE70.

inline constexpr uint32_t kGroupBytes = 364;
inline constexpr uint32_t kGroupTail = 340;  // From +24 to the end.

// Not game limits. The largest map read so far has 258 groups. Handles index
// their table with a signed half-word (82080780).
inline constexpr uint32_t kGroups = 1024;
inline constexpr uint32_t kSlots = 4096;
inline constexpr uint32_t kHandles = kSquadSlots;

struct Scene {
  uint32_t map, manager, simulation;
  uint8_t loaded;
  bool operator==(const Scene&) const = default;
};

struct Range {
  uint32_t first, count;
};

struct Owner {
  uint32_t squad, handle;
  bool twice;
};

inline constexpr uint32_t kUnmatchedGroup = UINT32_MAX;

struct CampaignRoster {
  const Profile& profile;
  const UnitStep& units;
  const Step& player;  // The global pair can be stale. See ResolvePlayer.
  // Validated handles in one step cannot share an actor-table index.
  std::bitset<kHandles> seen{};
  std::array<uint16_t, kGroups> order;
  uint32_t scripted{};  // Entries reserved at the end of the roster span.
};

template <class Memory, size_t N>
bool ReadWords(const Memory& read, uint64_t address, std::array<uint32_t, N>& out) {
  if (!read.Copy(address, out.data(), sizeof(out))) return false;
  for (auto& word : out) word = std::byteswap(word);
  return true;
}

template <class Memory>
bool ReadScene(const Memory& read, Scene& scene) {
  return read.Word(kSceneMap, scene.map) && read.Word(kSceneManager, scene.manager) &&
         read.Word(kSimulation, scene.simulation) && read.Copy(kSceneLoaded, &scene.loaded, 1);
}

// Begin and end of a vector are at address and address + 4.
template <class Memory>
RosterStatus ReadRange(const Memory& read, uint64_t address, uint32_t stride, uint32_t limit,
                       RosterStatus malformed, Range& out) {
  std::array<uint32_t, 2> ends;
  if (!ReadWords(read, address, ends)) return RosterStatus::unreadable;
  const auto [first, last] = ends;
  if (last < first || (!first && last) || (last - first) % stride ||
      (last - first) / stride > limit) return malformed;
  out = {first, (last - first) / stride};
  return RosterStatus::ok;
}

// The game's own test (82080780), plus the pointer that it would hand out.
template <class Memory>
bool Alive(const Memory& read, const Range& table, uint32_t handle, uint32_t object) {
  const uint32_t index = handle & 0xFFFFu;
  std::array<uint32_t, 2> entry;
  return object && index < table.count &&
         ReadWords(read, uint64_t{table.first} + 12 * uint64_t{index}, entry) &&
         entry[0] == handle && entry[1] == object;
}

// Records equal to the origin of the squad: how many, and the last of them.
template <class Memory>
bool FindGroup(const Memory& read, const Range& records, std::span<const uint32_t> ids,
               uint32_t id, uint32_t copy, uint32_t& group, uint32_t& matches,
               std::span<const uint16_t> order = {}) {
  std::array<std::byte, kGroupTail> mine, record;
  matches = 0;
  if (!read.Copy(copy, mine.data(), mine.size())) return false;
  const auto first = order.empty() ? 0u : static_cast<uint32_t>(
      std::lower_bound(order.begin(), order.end(), id,
                       [&](uint16_t row, uint32_t key) { return ids[row] < key; }) - order.begin());
  for (uint32_t i = first; i < ids.size(); ++i) {
    const uint32_t row = order.empty() ? i : order[i];
    if (ids[row] != id) {
      if (!order.empty()) break;
      continue;
    }
    if (!read.Copy(uint64_t{records.first} + kGroupBytes * uint64_t{row} + 24, record.data(),
                   record.size())) return false;
    if (std::memcmp(mine.data(), record.data(), mine.size())) continue;
    group = row;
    ++matches;
  }
  return true;
}

template <class Memory>
bool ReadUnit(const Memory& read, const Range& actors, const Owner& owner, RosterEntry& unit) {
  std::array<uint32_t, 3> state;  // +160 active byte, +164 own handle, +168 own pointer.
  std::array<uint32_t, 2> squad;  // Written by 82093BE8.
  if (!Alive(read, actors, unit.handle, unit.actor) ||
      !ReadWords(read, uint64_t{unit.actor} + 160, state) ||
      !ReadWords(read, uint64_t{unit.actor} + 820, squad) ||
      !read.Word(uint64_t{unit.actor} + 304, unit.kind) ||
      !read.Word(uint64_t{unit.actor} + 16, unit.object)) return false;
  unit.active = state[0] >> 24 ? 1 : 0;
  return state[1] == unit.handle && state[2] == unit.actor && squad[0] == owner.handle &&
         squad[1] == owner.squad;
}

// An unmatched slot is only a candidate after publishing a skeletal body
// of a catalogued type. The pose reader verifies the skeleton and class
// before the actor can enter a World.
template <class Memory>
bool ReadUnmatched(const Memory& read, const CampaignRoster& campaign, const Owner& owner,
                   RosterEntry& unit, Roster& info) {
  const auto& units = campaign.units;
  const uint32_t index = owner.handle & 0xFFFFu;
  if (index >= kHandles) {
    ++info.rejected;
    return false;
  }
  unit.group = campaign.profile.groups + index;
  // The broken receiver owns the published root, even after the original
  // graphic has left the bank. Check its identity in ReadUnit as usual.
  if (unit.kind == kCatapultKind && campaign.profile.unit(kBrokenCatapult)) return true;
  uint32_t object, skeleton;
  if (!Resolve(read, units.objects, unit.object, object) ||
      !read.Word(uint64_t{object} + 220, skeleton)) {
    ++info.rejected;
    return false;
  }
  if (!campaign.profile.unit(unit.kind)) {
    if ((skeleton || units.posed.Has(unit.object)) && !info.outside++) info.outside_kind = unit.kind;
    return false;
  }
  if (!skeleton) {
    ++info.rejected;
    return false;
  }
  return true;
}

template <class Memory>
RosterStatus ReadSquad(const Memory& read, const Range& actors, const Owner& owner,
                       uint32_t group, std::span<RosterEntry> out, Roster& info,
                       CampaignRoster* campaign) {
  std::array<uint32_t, 2> slots;  // +280 count, +284 list.
  if (!ReadWords(read, uint64_t{owner.squad} + 280, slots) || slots[0] > kSlots ||
      (slots[0] && !slots[1])) {
    ++info.rejected;
    return RosterStatus::ok;
  }
  if (group != kUnmatchedGroup) ++info.squads;
  std::array<uint32_t, 3 * 64> chunk;
  for (uint32_t slot = 0; slot < slots[0]; ++slot) {
    const uint32_t at = slot % 64;
    if (!at) {
      const auto size = std::min<uint32_t>(64, slots[0] - slot);
      if (!read.Copy(uint64_t{slots[1]} + 12 * uint64_t{slot}, chunk.data(), 12 * size)) {
        ++info.rejected;
        return RosterStatus::ok;
      }
    }
    RosterEntry unit{.group = group, .slot = slot, .actor = std::byteswap(chunk[3 * at + 1]),
                     .handle = std::byteswap(chunk[3 * at]), .kind = 0, .object = 0, .active = 0};
    // 82139448 and 8213C158 clear both words when the unit leaves.
    if (!unit.handle && !unit.actor) continue;
    if (campaign) {
      const auto is = [&](const Step& step) {
        return unit.handle == step.handle && unit.actor == step.actor;
      };
      if (is(campaign->units.step) || is(campaign->player)) continue;
    }
    if (!ReadUnit(read, actors, owner, unit)) {
      ++info.rejected;
      continue;
    }
    if (campaign) {
      // Without a root this step there is nothing to draw. Only drawable actors
      // may use up the output. The root of a broken catapult is in another object.
      if (!campaign->units.published.Has(unit.object) &&
          !(unit.kind == kCatapultKind && campaign->profile.unit(kBrokenCatapult))) continue;
    }
    if (group != kUnmatchedGroup && unit.kind > INT32_MAX) {
      ++info.rejected;
      continue;
    }
    if (campaign) {
      const auto index = unit.handle & 0xFFFFu;
      if (campaign->seen[index]) {
        ++info.rejected;
        continue;
      }
      campaign->seen.set(index);
      unit.squad = owner.handle;
      unit.actor = 0;
      if (group == kUnmatchedGroup && !ReadUnmatched(read, *campaign, owner, unit, info)) continue;
    }

    const auto scripted = campaign ? campaign->scripted : 0;
    if (info.count == out.size() - scripted) {
      if (!campaign) return RosterStatus::full;
      ++info.omitted;
      continue;
    }
    if (campaign && group == kUnmatchedGroup) {
      out[out.size() - ++campaign->scripted] = unit;
    } else {
      out[info.count++] = unit;
    }
  }
  return RosterStatus::ok;
}

template <class Memory>
RosterStatus ReadRoster(const Memory& read, std::span<RosterEntry> out, Roster& info,
                        CampaignRoster* campaign = nullptr) {
  Step step{};
  Scene scene{};
  uint8_t halted;
  info.step = ReadStep(read, step);
  if (info.step != Status::ok) return RosterStatus::no_step;
  if (campaign && campaign->units.step != step) return RosterStatus::changed;
  if (!ReadScene(read, scene) || !read.Copy(kHalted, &halted, 1)) return RosterStatus::unreadable;
  if (!scene.loaded || !scene.map || !scene.manager) return RosterStatus::no_mission;
  info.serial = step.serial;
  info.simulation = scene.simulation;
  info.halted = halted != 0;

  Range records, squads, actor_table, squad_table;
  auto status = ReadRange(read, uint64_t{scene.map} + 120, kGroupBytes, kGroups,
                          RosterStatus::bad_groups, records);
  if (status == RosterStatus::ok) {
    status = ReadRange(read, uint64_t{scene.manager} + 8, 12, kHandles, RosterStatus::bad_squads,
                       squads);
  }
  if (status == RosterStatus::ok) {
    status = ReadRange(read, kActorTable + 12, 12, kHandles, RosterStatus::bad_squads, actor_table);
  }
  if (status == RosterStatus::ok) {
    status = ReadRange(read, kSquadTable + 12, 12, kHandles, RosterStatus::bad_squads, squad_table);
  }
  if (status != RosterStatus::ok) return status;
  info.groups = records.count;
  if (campaign &&
      (campaign->profile.groups != records.count ||
       campaign->profile.group_ids.size() != records.count)) return RosterStatus::bad_groups;
  if (campaign &&
      (campaign->units.actors != actor_table.first ||
       campaign->units.actor_count != actor_table.count)) return RosterStatus::changed;

  std::array<uint32_t, kGroups> ids;
  std::array<Owner, kGroups> owners{};
  for (uint32_t i = 0; i < records.count; ++i) {
    if (!read.Word(uint64_t{records.first} + kGroupBytes * uint64_t{i}, ids[i])) {
      return RosterStatus::unreadable;
    }
    if (campaign && ids[i] != campaign->profile.group_ids[i]) return RosterStatus::bad_groups;
  }

  std::span<const uint16_t> order;
  if (campaign && records.count > 64) {
    auto rows = std::span(campaign->order).first(records.count);
    for (uint32_t i = 0; i < records.count; ++i) rows[i] = static_cast<uint16_t>(i);
    std::sort(rows.begin(), rows.end(), [&](uint16_t a, uint16_t b) {
      return ids[a] < ids[b];
    });
    order = rows;
  }

  // The manager puts team 0 first (82130BF0), so its order says nothing about
  // groups. Find every owner before trusting any of them.
  for (uint32_t i = 0; i < squads.count; ++i) {
    std::array<uint32_t, 2> entry, self;
    uint32_t id, copy, group = 0, matches = 0;
    if (!ReadWords(read, uint64_t{squads.first} + 12 * uint64_t{i}, entry)) {
      return RosterStatus::unreadable;
    }
    const auto [handle, squad] = entry;
    if (!Alive(read, squad_table, handle, squad) ||
        !ReadWords(read, uint64_t{squad} + 780, self) || self != entry ||
        !read.Word(uint64_t{squad} + 4, id) || !read.Word(uint64_t{squad} + 636, copy) ||
        (copy && !FindGroup(read, records, std::span(ids).first(records.count), id, copy, group,
                            matches, order))) {
      ++info.rejected;
    } else if (!matches) {
      ++info.foreign;
      if (campaign) {
        status = ReadSquad(read, actor_table, {squad, handle, false}, kUnmatchedGroup,
                           out, info, campaign);
        if (status != RosterStatus::ok) return status;
      }
    } else if (matches == 1 && !owners[group].squad) {
      owners[group] = {squad, handle, false};
    } else {
      // No squad has a better claim to the record, and their order can change
      // between steps. The squad index is a stable key for all of them.
      if (matches == 1) owners[group].twice = true;
      ++info.ambiguous;
      if (campaign) {
        status = ReadSquad(read, actor_table, {squad, handle, false}, kUnmatchedGroup,
                           out, info, campaign);
        if (status != RosterStatus::ok) return status;
      }
    }
  }

  for (uint32_t group = 0; group < records.count; ++group) {
    const auto& owner = owners[group];
    if (!owner.squad || (owner.twice && !campaign)) continue;
    status = ReadSquad(read, actor_table, owner, owner.twice ? kUnmatchedGroup : group, out, info,
                       campaign);
    if (status != RosterStatus::ok) return status;
  }

  if (campaign && campaign->scripted) {
    // Authored rows already occupy the prefix in order. Only move and sort
    // the exceptional suffix, which shares the same capacity as that prefix.
    auto tail = out.last(campaign->scripted);
    std::sort(tail.begin(), tail.end(), [](const RosterEntry& a, const RosterEntry& b) {
      return a.group < b.group || (a.group == b.group && a.slot < b.slot);
    });
    if (info.count < out.size() - tail.size()) {
      std::copy(tail.begin(), tail.end(), out.begin() + info.count);
    }
    info.count += campaign->scripted;
  }

  Step step_after{};
  Scene scene_after{};
  return ReadStep(read, step_after) == Status::ok && step_after == step &&
                 ReadScene(read, scene_after) && scene_after == scene
             ? RosterStatus::ok
             : RosterStatus::changed;
}

}  // namespace detail

// True if the current map is this one, as in "VF_IN.BSMAP". Pass upper case.
template <class Memory>
[[nodiscard]] bool is_mission(const Memory& reader, std::string_view name) {
  return detail::Named(reader, detail::kMissionName, name);
}

// Lists the units of BSMAP groups. The player's squad is never among them.
// On anything but ok, info.count is 0 and out must be ignored. The campaign
// reader leaves out a unit that it cannot trust and never fails because of it.
template <class Memory>
[[nodiscard]] RosterStatus read_roster(const Memory& reader, std::span<RosterEntry> out,
                                       Roster& info) {
  info = {};
  const auto status = detail::ReadRoster(reader, out, info);
  if (status != RosterStatus::ok) info.count = 0;
  return status;
}

template <class Memory>
[[nodiscard]] RosterStatus read_campaign_roster(const Memory& reader, const Profile& profile,
                                                const UnitStep& units, const detail::Step& player,
                                                std::span<RosterEntry> out, Roster& info) {
  info = {};
  if (!units.ready) return RosterStatus::no_step;
  detail::CampaignRoster campaign{profile, units, player, {}, {}};
  const auto status = detail::ReadRoster(reader, out, info, &campaign);
  if (status != RosterStatus::ok) info.count = 0;
  return status;
}

}  // namespace n3::mission

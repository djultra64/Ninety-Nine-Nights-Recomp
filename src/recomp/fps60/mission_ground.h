#pragma once

// Rings under the selected squads and the arrow over the assigned one, as the
// HUD layer submits them in 821E7448. U only, in the same step as the roster.
#include "mission_extras.h"
#include "mission_roster.h"
#include "mission_unit.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

namespace n3::mission::detail {

namespace ground_detail {

inline constexpr std::uint32_t kLayers = 0x825DA32C;  // Index at +36, pointers from +60.
inline constexpr std::uint32_t kLayerVtable = 0x8204E304;
inline constexpr std::uint32_t kArrowVtable = 0x8204A2A8;
inline constexpr std::uint32_t kPhase = 0x82B5B540;  // 82B5A4E8 + 4184, and the mode at +40.
inline constexpr std::uint32_t kSquadActors = 4096;

struct Table {
    Range actors{}, squads{};
};

// Virtual slot 29 with a zero argument, for every class of actor.
template<class Memory>
bool ReadFallen(const Memory& read, std::uint64_t actor, bool& dead) {
    std::uint32_t vtable, method, state = 0, count;
    if (!read.Word(actor, vtable) || !read.Word(std::uint64_t{vtable} + 116, method)) return false;
    const std::uint32_t at = method == 0x820AB240 ? 1104 : method == 0x820B52F8 ? 1340 : 0;
    if (!at && method != 0x8209E590) return false;
    if (at && !read.Word(actor + at, state)) return false;
    if (!state) return ReadByte(read, actor + 716, dead);
    if (state == 2) {
        if (!read.Word(actor + at + 4, count)) return false;
        dead = count != 0;
    } else {
        dead = state != 1;
    }
    return true;
}

template<class Memory>
bool ReadSquad(const Memory& read, const Table& table, std::uint32_t squad, GroundMarks& out,
               bool guard) {
    std::array<std::uint32_t, 2> list;
    if (!ReadWords(read, std::uint64_t{squad} + 280, list)) return false;
    const auto [count, first] = list;
    if (count > kSquadActors || (count && !first)) return false;
    const auto start = out.count;
    bool fighting = false;
    for (std::uint32_t i = 0; i < count; ++i) {
        std::array<std::uint32_t, 2> entry;
        if (!ReadWords(read, first + 12 * std::uint64_t{i}, entry)) return false;
        const std::uint64_t actor = entry[1];
        if (!Alive(read, table.actors, entry[0], entry[1])) continue;
        bool active, dead;
        if (!ReadByte(read, actor + 160, active) || !ReadFallen(read, actor, dead)) return false;
        if (dead) continue;
        std::uint32_t health;
        if (!read.Word(actor + 664, health)) return false;
        // int(health) > 0, on the guest bits.
        fighting |= health < 0x7F800000u && health >= std::bit_cast<std::uint32_t>(1.f);
        if (!active) continue;
        GroundMark mark{entry[0]};
        std::uint32_t data, size;
        if (!ReadFloat(read, actor + 80, mark.x) || !ReadFloat(read, actor + 88, mark.z) ||
            !read.Word(actor + 308, data) || !data || !read.Word(std::uint64_t{data} + 340, size))
            return false;
        if (!size || size > 10'000) continue;
        if (out.count == out.list.size()) break;
        mark.radius = static_cast<float>(size);
        out.list[out.count++] = mark;
    }
    if (guard && !fighting) out.count = start;  // 82139578
    return true;
}

template<class Memory>
bool ReadMarks(const Memory& read, std::uint32_t manager, GroundMarks& out) {
    Table table;
    if (ReadRange(read, kActorTable + 12, 12, kHandles, RosterStatus::bad_squads, table.actors) != RosterStatus::ok ||
        ReadRange(read, kSquadTable + 12, 12, kHandles, RosterStatus::bad_squads, table.squads) != RosterStatus::ok)
        return false;
    // Two guards, the squad under the sight and the one assigned to the arrow.
    std::uint32_t guide;
    std::array<std::uint32_t, 9> entries;
    if (!read.Word(std::uint64_t{manager} + 108, guide)) return false;
    if (!guide) return true;
    if (!ReadWords(read, guide, entries)) return false;
    const auto squad = [&](unsigned i) {
        const auto handle = entries[3*i], address = entries[3*i + 1];
        return Alive(read, table.squads, handle, address) ? address : 0;
    };
    const std::array guards{squad(0), squad(1)};
    const auto target = squad(2);
    if (target && target != guards[0] && target != guards[1]) {
        if (!ReadSquad(read, table, target, out, false)) return false;
        out.targets = out.count;
    }
    for (const auto guard : guards) {
        bool active;
        if (!guard) continue;
        if (!ReadByte(read, std::uint64_t{guard} + 44, active)) return false;
        if (active && !ReadSquad(read, table, guard, out, true)) return false;
    }
    return true;
}

template<class Memory>
bool ReadArrow(const Memory& read, const UnitStep& units, std::uint32_t arrow, TargetArrow& out) {
    std::uint32_t vtable, id, object, skeleton, joints, palette;
    bool active, finite;
    if (!arrow) return true;
    const auto at = std::uint64_t{arrow};
    if (!read.Word(at, vtable) || vtable != kArrowVtable || !ReadByte(read, at + 112, active) ||
        !read.Word(at + 28, id)) return false;
    // It is submitted only while the assigned squad has somebody alive.
    if (!active || !units.published.Has(id)) return true;
    if (!Resolve(read, units.objects, id, object)) return false;
    const auto graphic = std::uint64_t{object};
    if (!ReadMatrices(read, graphic + 16 + 64 * units.step.bank, &out.root, 1, finite) || !finite)
        return false;
    out.object = id;
    out.on = true;
    if (!units.posed.Has(id) || !read.Word(graphic + 220, skeleton) || !skeleton ||
        !read.Word(std::uint64_t{skeleton} + 12, joints) || !joints || joints > TargetArrow::kJoints ||
        !read.Word(graphic + 376 + 4 * units.step.bank, palette) || !palette ||
        !ReadMatrices(read, palette, out.palette.data(), joints, finite) || !finite) return true;
    out.joints = joints;
    return true;
}

}  // namespace ground_detail

template<class Memory>
void ReadGround(const Memory& read, const UnitStep& units, const Scene& scene, Extras& out) {
    using namespace ground_detail;
    std::uint32_t index, layer, vtable, phase, mode, arrow;
    bool visible;
    if (!read.Word(kLayers + 36, index)) {
        ++out.faults.ground;
        return;
    }
    if (index >= 256) return;  // No HUD at all, as while loading.
    const auto entry = std::uint64_t{kLayers} + 60 + 4 * index;
    if (!read.Word(entry, layer)) {
        ++out.faults.ground;
        return;
    }
    if (!layer) return;
    const auto at = std::uint64_t{layer};
    if (!read.Word(at, vtable) || vtable != kLayerVtable || !ReadByte(read, at + 8, visible) ||
        !read.Word(kPhase, phase) || !read.Word(kPhase + 40, mode) || !read.Word(at + 20, arrow)) {
        ++out.faults.ground;
        return;
    }
    if (!visible || phase == 5 || phase == 6 || (!phase && mode == 14)) return;
    if (!ReadMarks(read, scene.manager, out.marks)) {
        out.marks.count = out.marks.targets = 0;
        ++out.faults.ground;
    }
    if (units.ready && !ReadArrow(read, units, arrow, out.arrow)) {
        out.arrow.on = false;
        ++out.faults.arrow;
    }
}

}  // namespace n3::mission::detail

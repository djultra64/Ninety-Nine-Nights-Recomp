#pragma once

#include "mission_player.h"
#include "mission_roster.h"
#include "mission_stream.h"
#include "mission_unit.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstdint>
#include <span>

namespace n3::mission::detail {

inline constexpr std::uint32_t kProjectileList = 0x82B4813C;
inline constexpr std::uint32_t kThrowOwnerType = 1004;

template<class Memory>
bool ResolveProjectileCamera(const Memory& read, const UnitStep& step,
                             std::uint64_t identity, std::uint32_t& camera) {
    const auto camera_id = static_cast<std::uint32_t>(identity);
    std::uint32_t owner, live_id, type;
    return read.Word(kPlayerCamera, owner) && owner && owner == (identity >> 32) &&
           read.Word(std::uint64_t{owner} + 16, live_id) && live_id == camera_id &&
           Resolve(read, step.objects, camera_id, camera) &&
           read.Word(std::uint64_t{camera} + 12, type) && type == kCameraObject;
}

template<class Memory>
const UnitSpec* ProjectileModel(const Memory& read, const UnitStep& step, std::uint32_t object,
                                std::uint32_t vtable, std::span<const UnitSpec* const> specs) {
    constexpr std::uint32_t skin_slots = 3000;
    constexpr std::uint64_t skin_table = 51768;
    const std::uint64_t graphic = object;
    std::uint32_t type, model, model_path, skin_id, skin, skin_path;
    bool enabled;
    if (!read.Word(graphic + 12, type) || type != 0 ||
        !ReadByte(read, graphic + 152, enabled) || !enabled ||
        !read.Word(graphic + 144, model) || !model ||
        !read.Word(std::uint64_t{model} + 16, model_path) ||
        !read.Word(graphic + 4, skin_id) || skin_id >= skin_slots ||
        !read.Word(std::uint64_t{step.step.engine} + skin_table + 4 * skin_id, skin) ||
        !skin || !read.Word(skin, skin_path)) return nullptr;

    Name model_name{}, skin_name{};
    if (!ReadAssetName(read, model_path, model_name) ||
        !ReadAssetName(read, skin_path, skin_name)) return nullptr;
    const auto bm = name_of(model_name);
    const auto material = name_of(skin_name);
    if (!bm.ends_with(".BM") || !material.ends_with(".SKIN") ||
        bm.substr(0, bm.size() - 3) != material.substr(0, material.size() - 5)) return nullptr;

    const UnitSpec* chosen = nullptr;
    for (const auto* spec : specs) {
        if (!spec || spec->actor_class != vtable || spec->joints != 1 ||
            name_of(spec->skeleton) != bm) continue;
        if (chosen) return nullptr;
        chosen = spec;
    }
    return chosen;
}

template<class Memory>
bool IsPlayerThrowOwner(const Memory& read, const Step& player, const Range& handles) {
    const std::uint64_t actor = player.actor;
    std::uint32_t vtable, type;
    std::array<std::uint32_t, 2> identity;
    // Confirm the owner's own identity and generation before accepting shots.
    // Neither depends on a pose: the player can throw out of sight.
    return player.handle && Alive(read, handles, player.handle, player.actor) &&
           read.Word(actor, vtable) && vtable == kPlayerVtables[kThrowOwnerType - 1001] &&
           read.Word(actor + 1104, type) && type == kThrowOwnerType &&
           ReadWords(read, actor + 164, identity) &&
           identity[0] == player.handle && identity[1] == player.actor;
}

// Called after the real roster and before end_units. Effects can leave gaps
// without rejecting the world. Only channel 0 has a proven rigid model path.
template<class Memory>
void ReadProjectiles(const Memory& read, const UnitStep& step, const Step& player,
                     const Profile& profile, World& world, Observed& obs) {
    obs.shots = obs.shot_gaps = obs.water_bombs = obs.throws = 0;
    const auto first_shot = world.size;
    if (!step.ready || first_shot > world.units.size()) {
        ++obs.shot_gaps;
        return;
    }

    // Unlike the active projectile vector, the 12-byte handle table is shared
    // with the actors. Validate the full handle in that table before using a graphic.
    std::array<std::uint32_t, 3> list{};
    if (!ReadWords(read, kProjectileList + 4, list)) {
        ++obs.shot_gaps;
        return;
    }
    const auto [first, last, capacity] = list;
    if (((first | last | capacity) & 3u) || (!first && capacity) || last < first ||
        capacity < last || (last - first) / 4 > kHandles) {
        ++obs.shot_gaps;
        return;
    }
    if (first == last) return;

    Range handles{};
    if (!step.actors || (step.actors & 3u) ||
        ReadRange(read, kActorsFirst, 12, kHandles, RosterStatus::bad_squads, handles) != RosterStatus::ok ||
        handles.first != step.actors || handles.count != step.actor_count) {
        ++obs.shot_gaps;
        return;
    }

    ObjectSet visible{};
    std::uint32_t camera;
    const auto engine = std::uint64_t{step.step.engine};
    const std::uint64_t bank = 16u * step.step.bank;
    if (!ResolveProjectileCamera(read, step, world.camera, camera) ||
        !AddAll(read, engine + 20408, visible) ||
        !visible.Has(static_cast<std::uint32_t>(world.camera))) {
        ++obs.shot_gaps;
        return;
    }
    visible = {};
    if (!AddAll(read, std::uint64_t{camera} + 560 + bank, visible) ||
        !AddAll(read, std::uint64_t{camera} + 592 + bank, visible)) {
        ++obs.shot_gaps;
        return;
    }

    const std::array specs{profile.unit(kShotBase + 1), profile.unit(kShotBase + 2),
                           profile.unit(kShotBase + 3), profile.unit(kWaterBomb)};
    // Profiles prepared before throws have none of these three descriptors.
    const auto* first_throw = profile.player.type == kThrowOwnerType
        ? profile.unit(kThrowFirst) : nullptr;
    const bool player_throws = first_throw && IsPlayerThrowOwner(read, player, handles);
    std::array<const UnitSpec*, kThrowLast - kThrowFirst + 1> throw_specs{};
    if (player_throws) {
        throw_specs[0] = first_throw;
        for (std::uint32_t kind = kThrowFirst + 1; kind <= kThrowLast; ++kind)
            throw_specs[kind - kThrowFirst] = profile.unit(kind);
    }
    const auto group = profile.groups + kSquadSlots;
    const auto total = (last - first) / 4;
    const auto scan = std::min(total, kMaxUnits);
    obs.shot_gaps += total - scan;  // Entries outside the per-step read budget.

    ObjectSet received{};
    std::bitset<kHandles> visited;
    std::array<std::uint32_t, 128> addresses;
    for (std::uint32_t offset = 0; offset < scan;) {
        const auto count = std::min(scan - offset, static_cast<std::uint32_t>(addresses.size()));
        if (!read.Copy(std::uint64_t{first} + 4 * offset, addresses.data(),
                       count * sizeof(addresses[0]))) {
            obs.shot_gaps += count;
            offset += count;
            continue;
        }
        offset += count;
        for (const auto address : std::span(addresses).first(count)) {
            const std::uint64_t entity = std::byteswap(address);
            std::uint32_t vtable;
            if (!entity || !read.Word(entity, vtable)) {
                ++obs.shot_gaps;
                continue;
            }
            const bool rock = vtable == kCatapultShotClass;
            const bool thrown = player_throws && vtable == kThrowClass;
            // WaterBomb uses the common +16 graphic only until 820CBEC8
            // clears +162. Its +268 and +272 are not auxiliary graphic IDs.
            if (!rock && vtable != kArrowClass && vtable != kWaterBombClass && !thrown) continue;

            std::array<std::uint32_t, 3> state;  // +160 flags, +164 handle, +168 self.
            if (!ReadWords(read, entity + 160, state)) {
                ++obs.shot_gaps;
                continue;
            }
            const auto [flags, handle, self] = state;
            if (!(flags & 0xFF000000u) || (flags & 0x00FF0000u)) continue;
            if (self != entity || !Alive(read, handles, handle, self)) {
                ++obs.shot_gaps;
                continue;
            }

            const auto index = handle & 0xFFFFu;
            if (visited[index]) continue;
            visited.set(index);

            if (rock) {
                std::array<std::uint32_t, 2> auxiliary;
                // 820C9D98 publishes smoke and impact through type-5 FX containers.
                // Their billboards belong to the world particle pass. Only +16 is a rock mesh.
                if (!ReadWords(read, entity + 268, auxiliary)) {
                    ++obs.shot_gaps;
                } else {
                    for (std::size_t i = 0; i < auxiliary.size(); ++i) {
                        const auto id = auxiliary[i];
                        if ((i && id == auxiliary[0]) || !visible.Has(id)) continue;
                        std::uint32_t object, table, type;
                        if (!step.published.Has(id) || !Resolve(read, step.objects, id, object) ||
                            !read.Word(object, table) || table != 0x82051098u ||
                            !read.Word(std::uint64_t{object} + 12, type) || type != 5)
                            ++obs.shot_gaps;
                    }
                }
                std::uint32_t phase;
                if (!read.Word(entity + 256, phase)) {
                    ++obs.shot_gaps;
                    continue;
                }
                if (phase != UINT32_MAX) continue;  // 820C9D98 only delegates to 820807E0 at -1.
            }
            if (!(flags & 0x0000FF00u)) continue;  // 820807E0 checks +162.

            std::uint32_t id;
            if (!read.Word(entity + 16, id) || (id != UINT32_MAX && id >= step.objects.count)) {
                ++obs.shot_gaps;
                continue;
            }
            if (!visible.Has(id)) continue;

            if (received.Has(id)) continue;
            std::uint32_t remaining{};
            if (thrown) {
                // RC3 copies the shooter's handle and self into +192/+196.
                // +256 counts down from 400 until the entity is retired.
                std::array<std::uint32_t, 2> owner;
                if (!ReadWords(read, entity + 192, owner)) {
                    ++obs.shot_gaps;
                    continue;
                }
                if (owner[0] != player.handle || owner[1] != player.actor) continue;
                if (!read.Word(entity + 256, remaining)) {
                    ++obs.shot_gaps;
                    continue;
                }
                if (!remaining || remaining > 400) continue;
            }
            std::uint32_t object;
            if (world.size == world.units.size() || !step.published.Has(id) ||
                !Resolve(read, step.objects, id, object)) {
                ++obs.shot_gaps;
                continue;
            }
            const auto catalogue = thrown ? std::span<const UnitSpec* const>{throw_specs}
                                          : std::span<const UnitSpec* const>{specs};
            const auto* spec = ProjectileModel(read, step, object, vtable, catalogue);
            Matrix root{};
            bool finite;
            if (!spec || !ReadMatrices(read, std::uint64_t{object} + 16 + 64u * step.step.bank,
                                       &root, 1, finite) || !finite) {
                ++obs.shot_gaps;
                continue;
            }
            received.Add(id);
            auto& member = world.units[world.size++];
            member = {group, index * 4u, spec->kind, handle, kUnitRootValid, 0, 0, root, id};
            if (thrown && remaining < 80) member.phase = static_cast<float>(remaining) / 80.f;
        }
    }

    std::array<std::uint32_t, 3> after{};
    std::uint32_t camera_after;
    if (!ReadWords(read, kProjectileList + 4, after) || after != list ||
        !ResolveProjectileCamera(read, step, world.camera, camera_after) || camera_after != camera) {
        obs.shot_gaps += std::max(1u, world.size - first_shot);
        world.size = first_shot;
        return;
    }
    obs.shots = world.size - first_shot;
    auto shots = std::span(world.units).subspan(first_shot, obs.shots);
    obs.water_bombs = static_cast<std::uint32_t>(std::ranges::count(shots, kWaterBomb, &Member::kind));
    if (player_throws)
        obs.throws = static_cast<std::uint32_t>(std::ranges::count_if(shots, throw_kind, &Member::kind));
    std::ranges::sort(shots, {}, &Member::slot);
}

}  // namespace n3::mission::detail

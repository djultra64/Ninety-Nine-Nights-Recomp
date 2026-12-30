#pragma once

#include "mission_projectile.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace n3::mission::detail {

inline constexpr std::uint32_t kRyviusOwnerType = 1007;
// Start with the player, then cap the optional guest reads for roster owners.
inline constexpr std::size_t kRyviusOwnerBudget = 8;
inline constexpr std::uint64_t kRyviusOffset = 1456;
inline constexpr std::uint64_t kRyviusGraphics = 4544;
inline constexpr std::uint64_t kRyviusBubbles = 224;
inline constexpr std::uint64_t kRyviusBubbleStride = 96;

// The last word contains the live, emitting and retired bytes.
using RyviusGraphics = std::array<std::uint32_t, kRyviusSlots + 1>;

struct RyviusOwner {
    std::uint32_t handle;
    const RosterEntry* roster;  // Null for the player; never retained across steps.
};

struct RyviusAsset {
    std::uint32_t model{}, skin_id{};
};

template<class Memory>
bool ReadRyviusTables(const Memory& read, const UnitStep& step, Range& actors) {
    std::array<std::uint32_t, 2> objects;
    return step.actors && !(step.actors & 3u) && step.objects.table && !(step.objects.table & 3u) &&
           step.objects.count <= kObjectCapacity &&
           TrailGuestRange(step.objects.table, 4 * std::uint64_t{step.objects.count}) &&
           ReadRange(read, kActorsFirst, 12, kHandles, RosterStatus::bad_squads, actors) == RosterStatus::ok &&
           actors.first == step.actors && actors.count == step.actor_count &&
           ReadWords(read, std::uint64_t{step.step.engine} + 66268, objects) &&
           objects[0] == step.objects.count && objects[1] == step.objects.table;
}

template<class Memory>
bool IsRyviusMap(const Memory& read, MapKey expected) {
    Name name{};
    if (!ReadAssetName(read, kMissionName, name)) return false;
    auto stem = name_of(name);
    if (stem.ends_with(".BSMAP")) stem.remove_suffix(6);
    return map_key(stem) == expected;
}

template<class Memory>
bool ReadRyviusOwner(const Memory& read, const RyviusOwner& owner, std::uint32_t address,
                     RyviusGraphics& ids, bool& drawable) {
    const std::uint64_t actor = address;
    const auto companion = actor + kRyviusOffset;
    std::uint32_t vtable, type;
    std::array<std::uint32_t, 3> actor_state;  // +160 activity, +164 handle, +168 self.
    if ((actor & 3u) || !TrailGuestRange(actor, kRyviusOffset + kRyviusGraphics + sizeof(ids)) ||
        !read.Word(actor, vtable) || vtable != kPlayerVtables[kRyviusOwnerType - 1001] ||
        !read.Word(actor + 1104, type) || type != kRyviusOwnerType ||
        !ReadWords(read, actor + 160, actor_state) || actor_state[1] != owner.handle ||
        actor_state[2] != address) return false;
    if (owner.roster) {
        std::uint32_t kind, squad;
        if (!read.Word(actor + 304, kind) || kind != owner.roster->kind ||
            !read.Word(actor + 820, squad) || squad != owner.roster->squad) return false;
    }

    drawable = false;
    if (!(actor_state[0] >> 24)) return true;
    std::array<std::uint32_t, 2> embedded_owner;
    if (!read.Word(companion, vtable) || vtable != kRyviusClass ||
        !ReadWords(read, companion + 16, embedded_owner) ||
        embedded_owner[0] != owner.handle || embedded_owner[1] != address ||
        !ReadWords(read, companion + kRyviusGraphics, ids)) return false;

    const auto flags = ids.back();
    // Finishing emission can still leave live bubbles and a shrinking core.
    drawable = (flags >> 24) == 1 && !(flags & 0x0000FF00u);
    return true;
}

template<class Memory>
bool ReadRyviusRoot(const Memory& read, const UnitStep& step, std::uint32_t id,
                    RyviusAsset& accepted, Matrix& root) {
    std::uint32_t object, type, skin_id, model;
    bool enabled;
    if (!Resolve(read, step.objects, id, object)) return false;
    const std::uint64_t graphic = object;
    if ((graphic & 3u) || !TrailGuestRange(graphic, 153) ||
        !read.Word(graphic + 12, type) || type != 0 ||
        !ReadByte(read, graphic + 152, enabled) || !enabled ||
        !read.Word(graphic + 4, skin_id) || skin_id >= 3000 ||
        !read.Word(graphic + 144, model) || !model) return false;

    if (model != accepted.model || skin_id != accepted.skin_id) {
        std::uint32_t model_path, skin, skin_path;
        Name mesh{}, material{};
        if (!read.Word(std::uint64_t{model} + 16, model_path) ||
            !read.Word(std::uint64_t{step.step.engine} + 51768 + 4u * skin_id, skin) ||
            !skin || !read.Word(skin, skin_path) ||
            !ReadAssetName(read, model_path, mesh) || name_of(mesh) != "WATERBOMBSPHERE.BM" ||
            !ReadAssetName(read, skin_path, material) || name_of(material) != "RYVIUS.SKIN") return false;
        accepted = {model, skin_id};
    }

    const auto matrix = graphic + 16 + 64u * step.step.bank;
    bool finite;
    std::uint32_t after;
    return ReadMatrices(read, matrix, &root, 1, finite) && finite &&
           Resolve(read, step.objects, id, after) && after == object;
}

template<class Memory>
void ReadRyvius(const Memory& read, const UnitStep& step, const Step& player, const Profile& profile,
                std::span<const RosterEntry> roster, World& world, Observed& obs) {
    obs.ryvius = obs.ryvius_gaps = 0;
    const auto* spec = profile.unit(kRyvius);
    if (!spec || spec->actor_class != kRyviusClass || spec->joints != 1) return;

    // Filter by host metadata before any reads. A campaign roster deliberately
    // carries no actor pointer. Even a matching entry must be resolved anew.
    std::array<RyviusOwner, kRyviusOwnerBudget> owners{};
    std::size_t count = 0;
    if (profile.player.type == kRyviusOwnerType && player.handle)
        owners[count++] = {player.handle, nullptr};
    for (const auto& entry : roster) {
        if (!entry.active || !entry.handle || entry.handle == player.handle) continue;
        const auto* type = profile.unit(entry.kind);
        if (!type || type->actor_class != kRyviusOwnerType) continue;
        if (count < owners.size()) owners[count++] = {entry.handle, &entry};
        else ++obs.ryvius_gaps;
    }
    if (!count) return;

    const auto first = world.size;
    const auto group = profile.groups + kSquadSlots + 1;
    Scene scene{};
    Range actors{};
    std::uint32_t camera;
    const std::uint64_t engine = step.step.engine;
    const auto bank = 16u * step.step.bank;
    if (!step.ready || step.step.bank > 1 || !profile.key || world.map != profile.key ||
        profile.groups > kGroups || first >= world.units.size() ||
        (first && world.units[first - 1].group >= group) ||
        !ReadScene(read, scene) || !scene.loaded || !scene.map || !scene.manager ||
        scene.simulation != world.simulation || !IsRyviusMap(read, profile.key) ||
        !ReadRyviusTables(read, step, actors) ||
        !ResolveProjectileCamera(read, step, world.camera, camera) ||
        !Contains(read, engine + 20408, static_cast<std::uint32_t>(world.camera))) {
        ++obs.ryvius_gaps;
        return;
    }

    // These are U's root list and the two lists for the specific player camera.
    const std::array vectors{engine + 20428 + bank, std::uint64_t{camera} + 560 + bank,
                             std::uint64_t{camera} + 592 + bank};
    using ListEnds = std::array<std::array<std::uint32_t, 2>, 3>;
    const auto read_ends = [&](ListEnds& ends) {
        for (std::size_t i = 0; i < ends.size(); ++i)
            if (!ReadWords(read, vectors[i] + 4, ends[i])) return false;
        return true;
    };
    struct Scratch {
        ObjectSet published, visible, claimed, ambiguous;
    };
    thread_local Scratch scratch;
    scratch = {};
    ListEnds list_ends{};
    if (!read_ends(list_ends) || !AddAll(read, vectors[0], scratch.published) ||
        !AddAll(read, vectors[1], scratch.visible) || !AddAll(read, vectors[2], scratch.visible)) {
        ++obs.ryvius_gaps;
        return;
    }

    constexpr auto absent = std::numeric_limits<std::uint32_t>::max();
    RyviusAsset asset{};
    for (const auto& owner : std::span(owners).first(count)) {
        const auto index = owner.handle & 0xFFFFu;
        std::array<std::uint32_t, 2> entry;
        if (!owner.handle || index >= actors.count ||
            !ReadWords(read, std::uint64_t{actors.first} + 12u * index, entry) ||
            entry[0] != owner.handle || !entry[1] || (!owner.roster && entry[1] != player.actor)) {
            ++obs.ryvius_gaps;
            continue;
        }
        const auto actor = entry[1];
        RyviusGraphics ids{};
        bool drawable;
        if (!ReadRyviusOwner(read, owner, actor, ids, drawable)) {
            ++obs.ryvius_gaps;
            continue;
        }
        if (!drawable) continue;

        const auto first_owner = world.size;
        for (std::uint32_t slot = 0; slot < kRyviusSlots; ++slot) {
            const auto id = ids[slot];
            if (id == absent) continue;
            if (id >= step.objects.count) {
                ++obs.ryvius_gaps;
                continue;
            }
            if (!scratch.visible.Has(id)) continue;

            float phase{};
            if (slot) {
                const auto bubble = std::uint64_t{actor} + kRyviusOffset +
                                    kRyviusBubbles + kRyviusBubbleStride * (slot - 1);
                std::array<std::uint32_t, 4> state;  // +72 dead byte through +84 float phase.
                if (!ReadWords(read, bubble + 72, state)) {
                    ++obs.ryvius_gaps;
                    continue;
                }
                if (state[0] >> 24) continue;  // The object's old matrix may still be in memory.
                if ((state[3] & 0x7F800000u) == 0x7F800000u) {
                    ++obs.ryvius_gaps;
                    continue;
                }
                phase = std::bit_cast<float>(state[3]);
            }
            if (scratch.claimed.Has(id)) {
                scratch.ambiguous.Add(id);
                ++obs.ryvius_gaps;
                continue;
            }
            scratch.claimed.Add(id);
            Matrix root{};
            if (world.size == world.units.size() || !step.published.Has(id) ||
                !scratch.published.Has(id) || !ReadRyviusRoot(read, step, id, asset, root)) {
                ++obs.ryvius_gaps;
                continue;
            }
            world.units[world.size++] = {
                .group = group, .slot = index * kRyviusSlots + slot, .kind = kRyvius,
                .identity = owner.handle, .flags = kUnitRootValid, .first = 0, .joints = 0,
                .root = root, .squad = id, .phase = phase,
            };
        }
        if (world.size != first_owner) {
            RyviusGraphics after{};
            if (!Alive(read, actors, owner.handle, actor) ||
                !ReadRyviusOwner(read, owner, actor, after, drawable) || !drawable || after != ids) {
                obs.ryvius_gaps += world.size - first_owner;
                world.size = first_owner;
            }
        }
    }
    if (world.size == first) return;

    // Retire only this optional suffix if the capture lost its authority.
    Scene scene_after{};
    Range actors_after{};
    ListEnds after{};
    std::uint32_t camera_after;
    if (!ReadRyviusTables(read, step, actors_after) ||
        !ResolveProjectileCamera(read, step, world.camera, camera_after) || camera_after != camera ||
        !Contains(read, engine + 20408, static_cast<std::uint32_t>(world.camera)) ||
        !read_ends(after) || after != list_ends || !ReadScene(read, scene_after) || scene_after != scene ||
        !IsRyviusMap(read, profile.key) || end_units(read, step) != UnitStatus::ok) {
        obs.ryvius_gaps += world.size - first;
        world.size = first;
        return;
    }
    const auto added = std::span(world.units).subspan(first, world.size - first);
    const auto rejected = std::ranges::remove_if(added, [&](const Member& member) {
        return scratch.ambiguous.Has(member.squad);
    });
    const auto removed = static_cast<std::uint32_t>(rejected.size());
    obs.ryvius_gaps += removed;
    world.size -= removed;
    obs.ryvius = world.size - first;
    std::ranges::sort(added.first(obs.ryvius), {}, &Member::slot);
}

}  // namespace n3::mission::detail

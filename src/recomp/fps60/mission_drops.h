#pragma once

// Inventory models published by RC3's SYS_ITEM draw. Authored by djultra64.
#include "mission_roster.h"
#include "mission_unit.h"

#include "mission_stream.h"

namespace n3::mission::detail {

inline constexpr std::uint32_t kInventoryDropClass = 0x8203FDBC;

struct InventoryDrop {
    std::uint32_t handle{}, graphic{}, object{}, item{}, age{};
    std::int16_t lifetime{};
    Matrix root{};
};

// Called on an entity from the live handle table of the current bank.
// The resolved graphic root already includes the composition done by 820807E0.
template<class Memory>
bool ReadInventoryDrop(const Memory& read, const UnitStep& step, std::uint32_t expected_handle,
                       std::uint32_t entity, InventoryDrop& out) {
    std::uint32_t vtable;
    if (!entity || !read.Word(entity, vtable) || vtable != kInventoryDropClass) return false;

    std::array<std::uint32_t, 3> identity;
    std::array<std::uint32_t, 4> state;
    std::uint32_t graphic;
    if (!ReadWords(read, std::uint64_t{entity} + 160, identity) ||
        !ReadWords(read, std::uint64_t{entity} + 192, state) ||
        !read.Word(std::uint64_t{entity} + 16, graphic)) return false;

    const auto [flags, handle, self] = identity;
    const auto [item, status, reserved, age] = state;
    // +160 active, +161 retiring, +162 mesh enabled, +196 already collected.
    if (!(flags & 0xFF000000u) || (flags & 0x00FF0000u) || !(flags & 0x0000FF00u) ||
        (status & 0xFF000000u) || self != entity || item == UINT32_MAX ||
        handle != expected_handle || !step.posed.Has(graphic) || !step.published.Has(graphic)) return false;

    std::uint32_t object;
    Matrix root{};
    bool finite;
    if (!Resolve(read, step.objects, graphic, object) ||
        !ReadMatrices(read, std::uint64_t{object} + 16 + 64u * step.step.bank, &root, 1, finite) ||
        !finite) return false;

    out = {handle, graphic, object, item, age, std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(status)), root};
    return true;
}

// kActorTable is the address of the registry itself. Only its +12 word is
// indirect: the beginning of the 12-byte handle records.
template<class Memory, class Emit>
void ReadInventoryDrops(const Memory& read, const UnitStep& step, Emit emit) {
    Step current;
    Range actors{};
    if (!step.ready || !step.actors || (step.actors & 3u) || !step.actor_count ||
        ReadStep(read, current) != Status::ok || current != step.step ||
        ReadRange(read, kActorsFirst, 12, kHandles, RosterStatus::bad_squads, actors) != RosterStatus::ok ||
        actors.first != step.actors || actors.count != step.actor_count) return;

    thread_local std::array<InventoryDrop, kMaxDrops> found;
    std::size_t used = 0;
    std::array<std::array<std::uint32_t, 3>, 128> records;
    for (std::uint32_t offset = 0; offset < actors.count && used < found.size();) {
        const auto count = std::min(actors.count - offset, static_cast<std::uint32_t>(records.size()));
        if (!read.Copy(std::uint64_t{actors.first} + 12u * offset, records.data(), 12u * count)) return;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto handle = std::byteswap(records[i][0]);
            const auto entity = std::byteswap(records[i][1]);
            if (!entity || (entity & 3u) || (handle & 0xFFFFu) != offset + i) continue;
            InventoryDrop drop;
            if (ReadInventoryDrop(read, step, handle, entity, drop)) {
                found[used++] = drop;
                if (used == found.size()) break;
            }
        }
        offset += count;
    }
    if (!used) return;

    Range after{};
    std::array<std::uint32_t, 2> objects;
    if (ReadRange(read, kActorsFirst, 12, kHandles, RosterStatus::bad_squads, after) != RosterStatus::ok ||
        after.first != actors.first || after.count != actors.count ||
        !ReadWords(read, std::uint64_t{current.engine} + 66268, objects) ||
        objects[0] != step.objects.count || objects[1] != step.objects.table ||
        ReadStep(read, current) != Status::ok || current != step.step) return;

    for (const auto& drop : std::span(found).first(used)) emit(drop);
}

// Read the actual SKIN selected by the game, including weapon drops.
// The object table can reuse IDs, so validate the mesh as well as the skin.
template<class Memory>
const SceneModel* DropModel(const Memory& read, const UnitStep& step, const Profile& profile,
                            const InventoryDrop& drop) {
    const std::uint64_t at = drop.object;
    std::uint32_t index, entry, skin_path, mesh, model_path;
    bool enabled;
    Name skin{}, name{};
    if (!ReadByte(read, at + 152, enabled) || !enabled ||
        !read.Word(at + 4, index) || index >= 3000 ||
        !read.Word(std::uint64_t{step.step.engine} + 51768 + 4 * index, entry) || !entry ||
        !read.Word(entry, skin_path) || !ReadAssetName(read, skin_path, skin) ||
        !read.Word(at + 144, mesh) || !mesh ||
        !read.Word(std::uint64_t{mesh} + 16, model_path) || !ReadAssetName(read, model_path, name))
        return nullptr;
    const auto* model = profile.scene_model(name_of(skin));
    return model && model->role == SceneRole::rigid && model->joints.size() == 1 &&
           name_of(model->model) == name_of(name) ? model : nullptr;
}

}  // namespace n3::mission::detail

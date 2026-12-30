#pragma once

// Live state of the scenery that the game can change. It is read from the
// objects themselves in every bank, whether or not a camera sees them: the
// published lists only hold what the 40 Hz view reaches.
//
// A doubtful row keeps its last state for the whole visit. It never mends a
// broken object, and never affects another row.
#include "mission_roster.h"
#include "mission_stream.h"
#include "pose.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

namespace n3::mission::detail {

inline constexpr std::uint32_t kPropManager = 0x82B59060;  // Scene +16, assigned by 820EB110.

template<class Memory>
bool ReadPropTable(const Memory& read, const Profile& profile, PropTable& out) {
    std::array<std::uint32_t, 2> header;
    if (!read.Word(kPropManager, out.manager) || !out.manager || (out.manager & 3u) ||
        !ReadWords(read, out.manager, header)) return false;
    out.count = header[0];
    out.objects = header[1];
    return out.count == profile.prop_count && out.objects && !(out.objects & 3u) &&
           4 * std::uint64_t{out.count} <= (std::uint64_t{1} << 32) - out.objects;
}

// Copy a row from the previous bank, or place it as the map does without one.
// Once per row and bank, since its matrices are appended to PropFrame::poses.
inline PropState& CarryProp(const Profile& profile, std::uint32_t row, const PropFrame* last, PropFrame& out) {
    const auto& spec = profile.prop_rows[row];
    auto& state = out.rows[row];
    state = last ? last->rows[row] : PropState{};
    const auto count = profile.prop_poses(spec, state.shown);
    auto* const poses = out.poses.data() + out.used;
    if (last) std::copy_n(last->poses.begin() + state.first, count, poses);
    else if (count) *poses = spec.root;  // At rest, only a chest or a rock has one.
    state.first = out.used;
    out.used += count;
    return state;
}

// PropState::frame of a wreck, which has no clips. Only two live poses in a row
// belong to one motion. A settled wreck never moves again.
inline constexpr std::uint16_t kWreckRest = 0;  // Whole, at the root. No pose was read yet.
inline constexpr std::uint16_t kWreckHeld = 1, kWreckLive = 2, kWreckSettled = 3;

// One object, copied at once. Its offsets serve as the addresses of a Memory.
struct PropImage {
    std::array<std::byte, 200> bytes;
    std::size_t size{};
    bool Copy(std::uint64_t at, void* out, std::size_t count) const {
        if (at > size || count > size - at) return false;
        std::memcpy(out, bytes.data() + at, count);
        return true;
    }
    bool Word(std::uint64_t at, std::uint32_t& value) const {
        if (!Copy(at, &value, sizeof(value))) return false;
        value = std::byteswap(value);
        return true;
    }
    // Within the size of the class.
    std::uint32_t word(std::uint32_t at) const {
        std::uint32_t value{};
        (void)Word(at, value);
        return value;
    }
    bool flag(std::uint32_t at) const { return bytes[at] != std::byte{}; }
};

// Class of the object that 820E0FA8 creates for a row, and the bytes used here.
constexpr std::pair<std::uint32_t, std::uint32_t> PropLayout(const PropRow& row) {
    switch (row.kind) {
    case PropClass::door: return {0x82046FC4, 188};
    case PropClass::trap: return {0x82047010, 192};
    case PropClass::chest: return {0x82047080, 168};
    case PropClass::dynamic: return {0x82046F9C, 180};
    case PropClass::pickup: return {0x82046F54, 112};
    case PropClass::breakable:
    case PropClass::mill: break;
    }
    return {row.mode == kPropBridge ? 0x82046FE8 : row.mode == kPropStone ? 0x82047058 : 0x82046F14, 200};
}

// The game keeps the cursor of a clip as a whole number in a float.
inline bool ReadPropClip(const PropImage& prop, std::uint32_t clip, std::uint32_t cursor,
                         const PropModel& model, PropState& state) {
    float value;
    if (clip >= model.clips || !ReadFloat(prop, cursor, value) || value < 0 ||
        value >= static_cast<float>(model.frames[clip])) return false;
    const auto frame = static_cast<std::uint16_t>(value);
    if (static_cast<float>(frame) != value) return false;
    state.clip = static_cast<std::uint8_t>(clip);
    state.frame = frame;
    return true;
}

// World matrices of the joints of a wreck, or the last ones on failure. 82269CF8
// builds a palette only in the steps that a camera sees. Once settled, 8226B468
// has stored one matrix per body at +904, and +960 gives the body of each joint.
template<class Memory>
bool ReadWreck(const Memory& read, const UnitStep& step, const PropModel& model, const PropRow& row,
               std::uint32_t prop, PropState& state, Matrix* poses) {
    constexpr std::uint32_t limit = 512;  // Also the one of the loader for the joints.
    thread_local std::array<Matrix, limit> bodies, world;
    const bool known = state.frame != kWreckRest;
    if (state.frame == kWreckLive) state.frame = kWreckHeld;
    if (!model.joints) {
        state.frame = kWreckSettled;
        return true;
    }
    std::uint32_t object, type, file, id;
    if (model.joints > limit || !Resolve(read, step.objects, state.object, object) ||
        !read.Word(std::uint64_t{object} + 12, type) || type != kClothObject) return false;
    if (!known && (!read.Word(std::uint64_t{object} + 144, file) || !file ||
                   !read.Word(std::uint64_t{file} + 16, file) || !Named(read, file, name_of(model.name))))
        return false;

    std::array<std::uint32_t, 16> lists, after;  // From +908 to +968.
    if (!ReadWords(read, std::uint64_t{object} + 908, lists)) return false;
    const auto first = lists[0], last = lists[1], slots = lists[14];
    if (!slots || lists[15] < slots || lists[15] - slots != 4 * model.joints) return false;
    bool finite;
    if (first != last) {
        std::array<std::uint32_t, limit> body;
        const auto count = (last - first) / 64;
        if (!first || last < first || (last - first) % 64 || count > limit ||
            !read.Copy(slots, body.data(), 4 * model.joints) ||
            !ReadMatrices(read, first, bodies.data(), count, finite) || !finite) return false;
        for (std::uint32_t i = 0; i < model.joints; ++i) {
            const auto slot = std::byteswap(body[i]);
            if (slot != UINT32_MAX && slot >= count) return false;
            world[i] = slot == UINT32_MAX ? row.root : bodies[slot];
        }
    } else {
        std::uint32_t serial;
        if (!read.Word(std::uint64_t{object} + 1384, serial)) return false;
        if (serial != step.step.serial) return true;  // Out of sight, not doubtful.
        Matrix root;
        if (ReadPose(read, object, step.step.bank, root, bodies.data(), model.joints) != Status::ok) return false;
        for (std::uint32_t i = 0; i < model.joints; ++i) {
            world[i] = fps60::Multiply(bodies[i], root);
            if (!bounded(world[i])) return false;
        }
    }
    if (!read.Word(std::uint64_t{prop} + 100, id) || id != state.object ||
        !ReadWords(read, std::uint64_t{object} + 908, after) || after != lists) return false;
    std::copy_n(world.begin(), model.joints, poses);
    state.frame = first != last ? kWreckSettled : kWreckLive;
    return true;
}

// Alpha of a rock at the end of its fall. 820D9140 only sends it while the
// count at +176 goes down. In between, the graphic object keeps the last one.
template<class Memory>
float ReadRockOpacity(const Memory& read, const UnitStep& step, const PropImage& prop, float held) {
    if (!prop.flag(172)) return 1.f;
    const auto count = prop.word(176);
    if (count - 1 < 39) return static_cast<float>(count) * .025f;
    std::uint32_t object;
    bool fades;
    float alpha{};
    if (!Resolve(read, step.objects, prop.word(100), object) ||
        !ReadByte(read, std::uint64_t{object} + 160, fades) ||
        (fades && !ReadFloat(read, std::uint64_t{object} + 164, alpha))) return held;
    return fades ? std::clamp(alpha, 0.f, 1.f) : 1.f;
}

// State of one row, already carried from the previous bank. False when it is
// doubtful. The state is then the last good one, or a whole wreck if all that is
// certain is that the object broke.
template<class Memory>
bool ReadProp(const Memory& read, const UnitStep& step, const Profile& profile, const PropRow& row,
              std::uint32_t prop, PropState& state, PropFrame& out) {
    // Within one row only a chest or a broken object asks for new matrices, and
    // never after having had others. The loader has room for all of them.
    const auto show = [&](PropShown shown, float opacity = 1.f) {
        const auto count = profile.prop_poses(row, shown);
        if (count != profile.prop_poses(row, state.shown)) {
            state.first = out.used;
            out.used += count;
        }
        state.shown = shown;
        state.opacity = opacity;
        return out.poses.data() + state.first;
    };
    if (!prop) {
        // The slot of an item that was never created is empty too. It was
        // collected only if this same table held it before.
        if (row.kind != PropClass::pickup || state.object) show(PropShown::hidden);
        return true;
    }
    const auto [vtable, size] = PropLayout(row);
    PropImage image;
    if (!read.Copy(prop, image.bytes.data(), size)) return false;
    image.size = size;
    if (image.word(0) != vtable) return false;
    const auto id = image.word(100);
    if (static_cast<std::int32_t>(id) <= 0) {  // Without a graphic object nothing is drawn.
        show(PropShown::hidden);
        return true;
    }

    const auto& whole = profile.prop_models[row.intact];
    Matrix root;
    bool finite;
    switch (row.kind) {
    case PropClass::pickup:
        if (image.word(108) != 7) return false;
        break;
    case PropClass::door:
        if (!ReadPropClip(image, image.word(180), 184, whole, state)) return false;
        break;
    case PropClass::trap:
        if (!ReadPropClip(image, image.word(184), 188, whole, state)) return false;
        break;
    case PropClass::chest:
        if (!ReadMatrices(image, 16, &root, 1, finite) || !finite) return false;
        state.object = id;
        if (image.flag(164) && !image.flag(165)) *show(PropShown::intact) = root;
        else show(PropShown::hidden);
        return true;
    case PropClass::dynamic:
        if (!ReadMatrices(image, 16, &root, 1, finite) || !finite) return false;
        state.object = id;
        *show(PropShown::intact, ReadRockOpacity(read, step, image, state.opacity)) = root;
        return true;
    case PropClass::breakable:
    case PropClass::mill:
        // 820DA878 only marks the object. 820DA040 replaces it in its next
        // update, or never if it has no body. Until then it is still whole.
        if (!image.flag(168) || image.flag(169) || !image.word(160)) {
            if (row.kind == PropClass::mill) {
                if (!ReadPropClip(image, 0, 188, whole, state)) return false;
            } else {
                state.clip = 0;
                state.frame = 0;
            }
            break;
        }
        // 820DA380. +196 counts until the wreck settles, and +172 its fading.
        const bool carried = state.object == id &&
                             (state.shown == PropShown::broken || state.shown == PropShown::both);
        auto shown = PropShown::broken;
        auto opacity = 1.f;
        if (row.mode < 2 && !image.word(196)) {
            const auto fade = image.word(172);
            if (fade > 100) return false;
            if (fade) opacity = static_cast<float>(fade) * .01f;
            if (!row.mode) shown = fade ? PropShown::both : PropShown::remains;
            else if (!fade) shown = PropShown::hidden;
        }
        state.object = id;
        auto* const poses = show(shown, opacity);
        if (shown != PropShown::broken && shown != PropShown::both) return true;
        const auto& wreck = profile.prop_models[row.broken];
        if (!carried) {
            state.clip = 0;
            state.frame = kWreckRest;
            std::fill_n(poses, wreck.joints, row.root);
        }
        return state.frame == kWreckSettled || ReadWreck(read, step, wreck, row, prop, state, poses);
    }
    state.object = id;
    show(PropShown::intact);
    return true;
}

// The conditions of 820E2018 before it fades the scenery. Off in doubt.
template<class Memory>
Occlusion ReadOcclusion(const Memory& read) {
    std::uint32_t manager, camera, view, actor;
    bool active, blocked, held;
    if (!read.Word(kPropManager, manager) || !manager || !ReadByte(read, std::uint64_t{manager} + 236, active) ||
        !active || !read.Word(kPlayerCamera, camera) || !camera ||
        !ReadByte(read, std::uint64_t{camera} + 268, blocked) || blocked ||
        !read.Word(std::uint64_t{camera} + 272, view) || !view ||
        !ReadByte(read, std::uint64_t{view} + 100, held) || held ||
        !read.Word(std::uint64_t{camera} + 240, actor) || !actor) return {};
    Occlusion out{true};
    const auto place = [&](std::uint32_t object, std::array<float, 2>& at) {
        return ReadFloat(read, std::uint64_t{object} + 80, at[0]) && bounded(at[0], 1e6f) &&
               ReadFloat(read, std::uint64_t{object} + 88, at[1]) && bounded(at[1], 1e6f);
    };
    return place(camera, out.eye) && place(actor, out.target) ? out : Occlusion{};
}

// Fills every row of World::props. `last` is Stream::scenery().
template<class Memory>
void ReadProps(const Memory& read, const UnitStep& step, const Profile& profile,
               const PropFrame* last, World& world, Observed& obs) {
    auto& out = world.props;
    const auto rows = static_cast<std::uint32_t>(profile.prop_rows.size());
    out.count = rows;
    if (!rows) return;

    const auto* const held = last;
    const auto keep_source = [&] {
        out.table = held ? held->table : PropTable{};
        out.simulation = held ? held->simulation : 0;
    };
    PropTable table, after;
    const bool ready = ReadPropTable(read, profile, table);
    if (ready) {
        // Another table, or a clock that went back, is a new start of the map.
        if (last && (table != last->table || world.simulation < last->simulation)) last = nullptr;
        out.table = table;
        out.simulation = world.simulation;
    } else {
        keep_source();
    }
    std::array<std::uint32_t, 256> slots;
    std::uint32_t first = 0, count = 0;
    for (std::uint32_t i = 0; i < rows; ++i) {
        const auto& row = profile.prop_rows[i];
        auto& state = CarryProp(profile, i, last, out);
        if (ready && row.ordinal - first >= count) {
            first = row.ordinal;
            count = std::min(static_cast<std::uint32_t>(slots.size()), table.count - first);
            if (!read.Copy(std::uint64_t{table.objects} + 4 * std::uint64_t{first}, slots.data(), 4 * count))
                count = 0;
        }
        if (!ready || !count || !ReadProp(read, step, profile, row, std::byteswap(slots[row.ordinal - first]),
                                          state, out)) ++obs.props_held;
    }
    if (ready && (!ReadPropTable(read, profile, after) || after != table)) {
        out.used = 0;
        keep_source();
        for (std::uint32_t i = 0; i < rows; ++i) (void)CarryProp(profile, i, held, out);
        obs.props_held = rows;
    }
    for (std::uint32_t i = 0; i < rows; ++i) {
        const auto& state = out.rows[i];
        const bool wreck = state.shown == PropShown::broken || state.shown == PropShown::both;
        switch (profile.prop_rows[i].kind) {
        case PropClass::pickup:
            obs.removed += state.shown == PropShown::hidden;
            obs.pickup_gaps += !state.object;
            break;
        case PropClass::door:
        case PropClass::trap:
            obs.props_moving += state.clip & 1u;
            break;
        default:
            obs.props_broken += wreck || state.shown == PropShown::remains;
            obs.props_moving += wreck && state.frame == kWreckLive;
            break;
        }
        obs.props_fading += state.opacity < 1.f;
    }
    obs.prop_poses = out.used;
}

}  // namespace n3::mission::detail

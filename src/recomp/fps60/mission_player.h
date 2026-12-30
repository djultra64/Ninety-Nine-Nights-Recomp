#pragma once

// Campaign player snapshot taken by U before ready. Only the producer reads
// guest memory. The consumer receives matrices and object IDs by value.
#include "mission_stream.h"
#include "mission_unit.h"
#include "mission_effect_links.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

namespace n3::mission {

// Owned by the update-thread observer until read_player returns. Capture the
// matrix by value after the child's +56 call in 8229E898, in the write bank.
struct PlayerAttachmentRoot {
    std::uint32_t id{}, object{}, model{}, joint{};
    Matrix matrix{};
};

struct PlayerAttachmentFrame {
    detail::Step step{};
    std::uint32_t body{};
    std::span<const PlayerAttachmentRoot> roots{};
    const EffectLinks* effects{};
};

enum class PlayerLinkBlock : std::uint8_t {
    none,
    by_joint,
    previous_bank,
    parent,
    child_identity,
    child_kind,
    graph,
    mixed_command,
    invalid_reader_bank,
    invalid_operand,
    draw_active,
    source,
    equipment,
};

// Counts of classified FX requests, including native graph no-ops. A queue
// check can still be followed by a rejection from the ordinary snapshot checks.
struct PlayerLinkObservation {
    std::uint32_t fx_adds{}, fx_removes{}, blocked_kind{}, pending{};
    PlayerLinkBlock block{};
};

namespace detail {

// RC3 constructors store these vtables at actor +0 and the corresponding
// CHARDATA unit type at +1104. Type 1002 uses the V4 reader.
inline constexpr std::array<std::uint32_t, 7> kPlayerVtables{
    0x82041570, kInphyyVtable, 0x82041CE0, 0x82046990,
    0x82041EC0, 0x82041748, 0x82046800,
};
static_assert(kMaxWeapons <= 32 && kMaxPieces <= 32);

inline bool ValidPlayerLayout(const PlayerSpec& spec) {
    if (!spec.joints || spec.joints > kPlayerMatrices ||
        spec.pieces.size() > kMaxPieces || spec.weapons.size() > kMaxWeapons) return false;
    for (std::size_t i = 0; i < spec.pieces.size(); ++i) {
        const auto& piece = spec.pieces[i];
        if (name_of(piece.model).empty() || piece.parent >= spec.joints ||
            piece.first < spec.joints || piece.first >= kPlayerMatrices ||
            !piece.count || piece.count > kPlayerMatrices - piece.first) return false;
        for (std::size_t j = 0; j < i; ++j) {
            const auto& earlier = spec.pieces[j];
            if (piece.first < earlier.first + earlier.count &&
                earlier.first < piece.first + piece.count) return false;
        }
    }
    return true;
}

inline Name UpperPlayerName(Name name) {
    for (char& c : name) c = Upper(c);
    return name;
}

template<class Memory>
bool ReadAssetName(const Memory& read, std::uint32_t address, Name& name) {
    if (!address) return false;
    std::array<char, 64> chunk;
    std::size_t length = 0;
    for (std::size_t read_count = 0; read_count < kNameBytes;) {
        const auto at = std::uint64_t{address} + read_count;
        const auto count = std::min({chunk.size(), kNameBytes - read_count,
                                     std::size_t(4096 - (at & 4095))});
        if (!read.Copy(at, chunk.data(), count)) return false;
        for (std::size_t i = 0; i < count; ++i) {
            const auto c = chunk[i];
            if (!c) {
                if (!length || length > name.size()) return false;
                std::fill(name.begin() + length, name.end(), '\0');
                return true;
            }
            if (c == '\\' || c == '/') {
                length = 0;
            } else {
                if (length < name.size()) name[length] = Upper(c);
                ++length;
            }
        }
        read_count += count;
    }
    return false;
}

template<class Memory>
Status ReadPlayerCloth(const Memory& read, const PlayerSpec& spec, const Step& step,
                       const Objects& objects, std::span<const std::uint32_t> children,
                       std::uint32_t first, std::uint32_t last, const ObjectSet& camera,
                       PlayerParts& parts) {
    if (spec.pieces.empty()) return Status::ok;

    std::array<std::uint32_t, kMaxPieces> seen{};
    for (std::uint64_t at = first; at < last; at += 12) {
        std::uint32_t id;
        if (!read.Word(at, id)) return Status::unreadable;
        if (id >= kObjectCapacity) continue;
        const bool attached = std::ranges::find(children, id) != children.end();
        if (!attached && !camera.Has(id)) continue;

        std::uint32_t object, type;
        if (!Resolve(read, objects, id, object)) return Status::bad_receiver;
        if (!read.Word(std::uint64_t{object} + 12, type)) return Status::unreadable;
        if (type != kClothObject) continue;
        if (attached) {
            bool enabled;
            if (!ReadByte(read, std::uint64_t{object} + 152, enabled)) return Status::unreadable;
            if (!enabled) continue;
        }

        // The type-6 color and shadow entries both suppress this piece.
        bool hidden;
        if (!ReadByte(read, std::uint64_t{object} + 1417, hidden)) return Status::unreadable;
        if (hidden) continue;

        std::uint32_t model, file;
        if (!read.Word(std::uint64_t{object} + 144, model)) return Status::unreadable;
        if (!model) continue;  // The draw path also skips a child with no model.
        Name name{};
        if (!read.Word(std::uint64_t{model} + 16, file) ||
            !ReadAssetName(read, file, name)) return Status::bad_model;
        const auto piece = std::find_if(spec.pieces.begin(), spec.pieces.end(), [&](const auto& item) {
            return name_of(name) == name_of(UpperPlayerName(item.model));
        });
        if (piece == spec.pieces.end()) continue;

        const auto i = static_cast<std::size_t>(piece - spec.pieces.begin());
        const auto bit = std::uint32_t{1} << i;
        if (parts.worn & bit) {
            if (seen[i] != id) return Status::bad_model;  // No unambiguous prepared slot.
            continue;
        }
        seen[i] = id;
        parts.worn |= bit;

        std::uint32_t serial, begin, end;
        if (!read.Word(std::uint64_t{object} + 1384, serial)) return Status::unreadable;
        if (serial != step.serial) continue;  // No physics palette for this step.
        if (!read.Word(std::uint64_t{object} + 964, begin) ||
            !read.Word(std::uint64_t{object} + 968, end)) return Status::unreadable;
        if (begin == end) continue;
        if (!begin || end < begin || end - begin != 4 * piece->count) return Status::bad_skeleton;

        const auto status = ReadPose(read, object, step.bank, parts.roots[i],
                                     parts.matrices.data() + piece->first, piece->count);
        if (status == Status::no_pose) continue;
        if (status != Status::ok) return status;
        parts.valid |= bit;
    }
    return Status::ok;
}

struct PlayerAttachmentGraph {
    std::array<std::uint32_t, 12> children{}, joints{};
    std::uint32_t count{};
    bool operator==(const PlayerAttachmentGraph&) const = default;
};

template<class Memory>
Status ReadPlayerAttachmentGraph(const Memory& read, std::uint32_t body, PlayerAttachmentGraph& graph) {
    const std::uint64_t graphic = body;
    if (!read.Word(graphic + 544, graph.count)) return Status::unreadable;
    if (graph.count > graph.children.size()) return Status::bad_receiver;
    if (!graph.count) return Status::ok;
    std::array<std::uint32_t, 24> links;
    if (!read.Copy(graphic + 548, links.data(), sizeof(links))) return Status::unreadable;
    for (std::size_t i = 0; i < graph.count; ++i) {
        graph.children[i] = std::byteswap(links[i]);
        graph.joints[i] = std::byteswap(links[graph.children.size() + i]);
    }
    return Status::ok;
}

struct PlayerWeaponView {
    const Step& step;
    const Objects& objects;
    const ObjectSet& visible;
    const ObjectSet& published;
    std::span<const std::uint32_t> children, joints;
    std::span<const PlayerAttachmentRoot> roots;
    bool draw_children, parent_color_path;
};

template<class Memory, class Visit>
Status VisitPlayerCommands(const Memory& read, std::uint32_t first, std::uint32_t last, Visit visit) {
    std::array<std::array<std::uint32_t, 5>, 16> commands;
    for (std::uint64_t at = first; at < last;) {
        const auto count = std::min<std::size_t>(commands.size(), (last - at) / 20);
        if (!read.Copy(at, commands.data(), count * sizeof(commands[0]))) return Status::unreadable;
        for (const auto& command : std::span(commands).first(count)) {
            if (const auto status = visit(command); status != Status::ok) return status;
        }
        at += count * sizeof(commands[0]);
    }
    return Status::ok;
}

// The body graph and its equipment are sampled before D applies this bank.
// Only single-child commands proved to affect a live FX object can be ignored.
template<class Memory>
Status CheckPlayerAttachmentCommands(const Memory& read, const Step& step, const Objects& objects,
                                     std::uint32_t body, std::uint32_t body_id, std::uint32_t joints,
                                     PlayerAttachmentGraph& graph, PlayerLinkObservation& links,
                                     const EffectLinks* effects, std::uint32_t camera_id) {
    const auto queue = std::uint64_t{step.engine} + 66276 + 16 * step.bank;
    std::uint32_t first, last;
    if (!read.Word(queue + 4, first) || !read.Word(queue + 8, last)) return Status::unreadable;
    if (last < first || (!first && last) || (first & 3) || (last - first) % 20 ||
        (last - first) / 4 > kVectorWords) return Status::bad_receiver;

    const auto block = [&](std::uint32_t kind, PlayerLinkBlock reason) {
        links.blocked_kind = kind;
        links.block = reason;
        return Status::changed;
    };

    // Bound distinct FX requests, including those that leave the graph unchanged.
    std::array<std::uint32_t, 24> affected;
    std::size_t affected_count = 0;
    std::uint32_t ordinal = 0;
    bool pending = false;
    bool other_writers = false;
    const auto status = VisitPlayerCommands(read, first, last, [&](const auto& command) {
        const auto index = ordinal++;
        const auto kind = std::byteswap(command[0]);
        if (kind < 16 || kind > 18 || std::byteswap(command[1]) != body_id) {
            other_writers |= (kind >= 16 && kind <= 18) || (kind >= 256 && kind <= 258);
            return Status::ok;
        }
        if (kind == 18) return block(kind, PlayerLinkBlock::by_joint);

        // 16 carries (joint, child). 17 carries only the child in word two.
        const bool adding = kind == 16;
        const auto id = std::byteswap(command[adding ? 3 : 2]);
        const auto joint = adding ? std::byteswap(command[2]) : UINT32_MAX;
        if (id == body_id || id >= objects.count || (adding && joint >= joints))
            return block(kind, PlayerLinkBlock::invalid_operand);

        if (!affected_count) {
            // U owns only the bank about to be offered. With two permits the previous D
            // can still change the shared graph or release an object ID.
            // C268 drains the deletions before advancing R.
            std::uint32_t reader_bank;
            if (!read.Word(0x82B4774C, reader_bank) || reader_bank > 1)
                return block(kind, PlayerLinkBlock::invalid_reader_bank);
            pending = reader_bank != step.bank;
            if (pending && !effects) return block(kind, PlayerLinkBlock::previous_bank);
            std::uint32_t parent, parent_table, parent_type;
            if (!Resolve(read, objects, body_id, parent) || parent != body ||
                !read.Word(body, parent_table) || !read.Word(std::uint64_t{body} + 12, parent_type) ||
                parent_type != 1 || (parent_table != 0x82050AE0 && parent_table != 0x82051F88))
                return block(kind, PlayerLinkBlock::parent);
            if (ReadPlayerAttachmentGraph(read, body, graph) != Status::ok)
                return block(kind, PlayerLinkBlock::graph);
        }

        // Validate what U emitted, not the state of an unconsumed D queue.
        // For a pending D the caller holds the guard around all shared reads.
        if (pending) {
            if (!effects->confirms(step, index, body_id, kind, id, joint))
                return block(kind, PlayerLinkBlock::source);
            ++links.pending;
        }
        std::uint32_t child, table, type;
        if (!Resolve(read, objects, id, child) || child == body ||
            !read.Word(child, table) || !read.Word(std::uint64_t{child} + 12, type))
            return block(kind, PlayerLinkBlock::child_identity);
        if (type != 5 || table != 0x82051098)
            return block(kind, PlayerLinkBlock::child_kind);

        const auto children = std::span(graph.children).first(graph.count);
        const auto existing = std::ranges::find(children, id);
        const bool present = existing != children.end();
        const auto seen = std::span(affected).first(affected_count);
        if (affected_count == affected.size() || std::ranges::find(seen, id) != seen.end())
            return block(kind, PlayerLinkBlock::graph);
        if (present) {
            const auto current_joint = graph.joints[existing - children.begin()];
            if (current_joint >= joints || (adding && current_joint != joint) ||
                std::find(existing + 1, children.end(), id) != children.end())
                return block(kind, PlayerLinkBlock::graph);
        }

        affected[affected_count++] = id;
        if (adding) {
            // D still dispatches the FX branch for an existing pair or a full graph.
            ++links.fx_adds;
        } else {
            // The earlier draw may have unlinked an expired FX via +44.
            // D's 17 is a no-op when the live, identified child has no edge.
            ++links.fx_removes;
        }
        return Status::ok;
    });
    if (status != Status::ok) return status;
    if (!affected_count) return ReadPlayerAttachmentGraph(read, body, graph);

    const auto child_ids = std::span(graph.children).first(graph.count);
    const auto fx = std::span(affected).first(affected_count);
    const auto touches_player = [&](std::uint32_t id) {
        return id == body_id || id == camera_id ||
               std::ranges::find(child_ids, id) != child_ids.end() ||
               std::ranges::find(fx, id) != fx.end();
    };
    if (other_writers) {
        const auto mixed = VisitPlayerCommands(read, first, last, [&](const auto& command) {
            const auto kind = std::byteswap(command[0]);
            if ((kind < 16 || kind > 18) && (kind < 256 || kind > 258)) return Status::ok;
            const auto target = std::byteswap(command[1]);
            if (kind <= 18 && target == body_id) return Status::ok;
            if (touches_player(target) ||
                (kind == 16 && touches_player(std::byteswap(command[3]))) ||
                (kind == 17 && touches_player(std::byteswap(command[2]))))
                return block(kind, PlayerLinkBlock::mixed_command);
            return Status::ok;
        });
        if (mixed != Status::ok) return mixed;
    }
    // Deletion runs after drawing. Match only the cleanup requested by the
    // same linked-effect owner. Any other removal of the body, its children
    // or the camera makes this interpretation of the U snapshot ambiguous.
    const auto removals = std::uint64_t{step.engine} + 66308 + 16 * step.bank;
    if (!read.Word(removals + 4, first) || !read.Word(removals + 8, last) ||
        last < first || (!first && last) || (first & 3) || (last - first) % 20 ||
        (last - first) / 4 > kVectorWords) return Status::bad_receiver;
    return VisitPlayerCommands(read, first, last, [&](const auto& command) {
        if (std::byteswap(command[0]) != 1) return Status::ok;
        const auto id = std::byteswap(command[1]);
        if (!touches_player(id)) return Status::ok;
        if (effects && effects->retires(id) && std::ranges::find(fx, id) != fx.end())
            return Status::ok;
        return block(1, PlayerLinkBlock::mixed_command);
    });
}

inline std::size_t PlayerWeaponSlot(const PlayerSpec& spec, const Name& name, std::uint32_t joint) {
    auto slot = spec.weapons.size();
    for (std::size_t i = 0; i < spec.weapons.size(); ++i) {
        if (name_of(name) != name_of(UpperPlayerName(spec.weapons[i]))) continue;
        if (slot == spec.weapons.size()) {
            slot = i;
            continue;
        }
        // The prepared copies for these two skeletons are right then left.
        // The inventory retains its joint when the weapon leaves the graph.
        if (spec.type == 1005 && joint == 92) return i;
        if (spec.type == 1006 && joint == 62) return i;
        if ((spec.type == 1005 && joint == 72) || (spec.type == 1006 && joint == 82)) return slot;
        return spec.weapons.size();
    }
    return slot;
}

// A weapon in sight without a usable matrix goes to missing, with its ID and
// joint. One that cannot be told apart is left out. Only a failed guest read
// returns something else than ok or bad_model.
template<class Memory>
Status CapturePlayerWeapon(const Memory& read, const PlayerSpec& spec, const PlayerWeaponView& view,
                           PlayerParts& parts, std::uint32_t& primary_slot, std::uint32_t id,
                           std::uint32_t joint, bool primary, bool from_inventory) {
    const auto child = std::ranges::find(view.children, id);
    const bool attached = child != view.children.end();
    if (attached ? !view.draw_children : !view.visible.Has(id)) return Status::ok;

    const auto present = parts.visible | parts.missing;
    for (auto bits = present; bits; bits &= bits - 1) {
        const auto i = std::countr_zero(bits);
        if (parts.identities[i] == id) {
            if (primary) primary_slot = i + 1;
            return Status::ok;
        }
    }

    std::uint32_t object, type, vtable;
    if (!Resolve(read, view.objects, id, object)) return Status::bad_receiver;
    const std::uint64_t graphic = object;
    if (!read.Word(graphic + 12, type) || !read.Word(graphic, vtable)) return Status::unreadable;
    // These rigid graphics share the root setter and the color draw entry.
    if (type != 0 || (vtable != 0x820512B0 && vtable != 0x82051A20 && vtable != 0x82051098))
        return from_inventory ? Status::bad_model : Status::ok;

    bool enabled;
    std::uint32_t model, mesh, file;
    if (!ReadByte(read, graphic + 152, enabled)) return Status::unreadable;
    if (!enabled) return Status::ok;
    if (!read.Word(graphic + 144, model) || !read.Word(graphic + 148, mesh))
        return Status::unreadable;
    if (!model || !mesh) return Status::ok;

    Name name{};
    if (!read.Word(std::uint64_t{model} + 16, file) || !ReadAssetName(read, file, name))
        return from_inventory ? Status::bad_model : Status::ok;
    const auto child_joint = attached ? view.joints[child - view.children.begin()] : UINT32_MAX;
    const auto slot = PlayerWeaponSlot(spec, name, from_inventory ? joint : child_joint);
    if (slot == spec.weapons.size()) {
        const bool known = std::ranges::any_of(spec.weapons, [&](const auto& weapon) {
            return name_of(UpperPlayerName(weapon)) == name_of(name);
        });
        return from_inventory || known ? Status::bad_model : Status::ok;
    }

    const auto bit = std::uint32_t{1} << slot;
    if (present & bit) return Status::bad_model;
    bool placed = false;
    if (attached) {
        // A world weapon matrix feeds color and shadow together. A parent
        // admitted only for shadows cannot authorize the color draw.
        if (child_joint >= spec.joints) return Status::bad_model;
        const auto root = std::ranges::find_if(view.roots, [&](const auto& entry) {
            return entry.id == id && entry.object == object && entry.model == model &&
                   entry.joint == child_joint;
        });
        placed = view.parent_color_path && root != view.roots.end();
        if (placed) parts.weapons[slot] = root->matrix;
    } else if (view.published.Has(id)) {
        if (!ReadMatrices(read, graphic + 16 + 64 * view.step.bank,
                          &parts.weapons[slot], 1, placed)) return Status::unreadable;
    }
    (placed ? parts.visible : parts.missing) |= bit;
    parts.identities[slot] = id;
    parts.weapon_joint[slot] = child_joint;
    if (primary) primary_slot = static_cast<std::uint32_t>(slot + 1);
    return Status::ok;
}

// On ok every weapon is in visible or in missing, and unusable ones are left
// out. On anything else nothing read here can be trusted, because the graph or
// its commands are ambiguous. last_worn covers a garment that could not be read.
template<class Memory>
Status ReadPlayerEquipment(const Memory& read, const PlayerSpec& spec, const Step& step,
                           const Objects& objects, std::uint32_t body, std::uint32_t body_id,
                           std::uint32_t camera_id, const PlayerAttachmentFrame& attachment_frame,
                           std::uint32_t last_worn, PlayerParts& parts,
                           std::uint32_t& weapon,
                           PlayerLinkObservation& links) {
    // D can still be changing the graph for the effects linked in this update.
    std::unique_lock guard(EffectLinks::drawing, std::defer_lock);
    if (attachment_frame.effects && attachment_frame.effects->count()) {
        if (step != attachment_frame.step || !attachment_frame.effects->valid()) {
            links.block = PlayerLinkBlock::source;
            return Status::changed;
        }
        if (!guard.try_lock()) {
            links.block = PlayerLinkBlock::draw_active;
            return Status::changed;
        }
    }

    const std::uint64_t actor = step.actor;
    std::uint32_t first, last, selected, linked_first, linked_last;
    if (!read.Word(actor + 456, first) || !read.Word(actor + 460, last) ||
        !read.Word(actor + 468, selected) || !read.Word(actor + 440, linked_first) ||
        !read.Word(actor + 444, linked_last)) return Status::unreadable;
    if (last < first || (!first && last) || (last - first) % 24 ||
        (last - first) / 4 > kVectorWords ||
        linked_last < linked_first || (!linked_first && linked_last) ||
        (linked_last - linked_first) % 12 || (linked_last - linked_first) / 4 > kVectorWords)
        return Status::bad_receiver;
    const auto inventory_count = (last - first) / 24;
    if (selected != UINT32_MAX && selected >= inventory_count) return Status::bad_receiver;
    if (first == last && linked_first == linked_last) return Status::ok;

    std::uint32_t camera;
    if (!Resolve(read, objects, camera_id, camera)) return Status::bad_receiver;
    ObjectSet visible{}, published{};
    if (!AddAll(read, std::uint64_t{camera} + 560 + 16 * step.bank, visible))
        return Status::unreadable;
    const bool body_in_color = visible.Has(body_id);
    if (!AddAll(read, std::uint64_t{camera} + 592 + 16 * step.bank, visible) ||
        !AddAll(read, std::uint64_t{step.engine} + 20428 + 16 * step.bank, published))
        return Status::unreadable;

    // A weapon can be present only in the inventory. Read both graph arrays
    // even when the actor has no linked records.
    PlayerAttachmentGraph graph;
    if (const auto status = CheckPlayerAttachmentCommands(read, step, objects, body, body_id,
                                                           spec.joints, graph, links,
                                                           attachment_frame.body == body && attachment_frame.effects &&
                                                           attachment_frame.effects->count() ? attachment_frame.effects : nullptr,
                                                           camera_id);
        status != Status::ok) return status;
    const auto children = std::span(graph.children).first(graph.count);
    const auto joints = std::span(graph.joints).first(graph.count);
    const std::uint64_t graphic = body;

    bool draw_children = false, parent_color_path = false;
    if (graph.count && visible.Has(body_id)) {
        std::uint32_t vtable, mesh;
        bool enabled, sprite_enabled;
        if (!read.Word(graphic, vtable) || !read.Word(graphic + 148, mesh) ||
            !ReadByte(read, graphic + 152, enabled) ||
            !ReadByte(read, graphic + 157, sprite_enabled)) return Status::unreadable;
        bool sprite = false;
        if (sprite_enabled) {
            std::uint32_t sprite_id;
            if (!read.Word(graphic + 224, sprite_id)) return Status::unreadable;
            if (!(sprite_id & 0x80000000u) &&
                !ReadByte(read, graphic + 470 + step.bank, sprite)) return Status::unreadable;
        }
        draw_children = enabled && mesh && !sprite;
        parent_color_path = body_in_color && (vtable == 0x82050AE0 || vtable == 0x82051F88);
    }
    // A garment without a palette follows its support bone.
    if (ReadPlayerCloth(read, spec, step, objects, children, linked_first, linked_last,
                        visible, parts) != Status::ok) parts.worn |= last_worn;

    const auto roots = attachment_frame.step == step && attachment_frame.body == body &&
                       attachment_frame.roots.size() <= 12
        ? attachment_frame.roots : std::span<const PlayerAttachmentRoot>{};
    const PlayerWeaponView view{step, objects, visible, published, children, joints, roots,
                                draw_children, parent_color_path};
    std::uint32_t primary_slot{};
    for (std::uint64_t at = first; at < last; at += 24) {
        std::uint32_t id, joint;
        if (!read.Word(at + 4, id)) return Status::unreadable;
        if (id == UINT32_MAX) continue;
        if (!read.Word(at + 16, joint)) return Status::unreadable;
        const bool primary = (at - first) / 24 == selected;
        const auto status = CapturePlayerWeapon(read, spec, view, parts, primary_slot, id, joint,
                                                primary, true);
        if (status == Status::unreadable) return status;
    }
    // A historical ID must still be owned by the graph. Once it leaves both
    // the inventory and the graph, it belongs to the separate loose-object path.
    if (draw_children) {
        for (std::uint64_t at = linked_first; at < linked_last; at += 12) {
            std::uint32_t id;
            if (!read.Word(at, id)) return Status::unreadable;
            if (std::ranges::find(children, id) == children.end()) continue;
            const auto status = CapturePlayerWeapon(read, spec, view, parts, primary_slot, id,
                                                    UINT32_MAX, false, false);
            if (status == Status::unreadable) return status;
        }
    }

    PlayerAttachmentGraph after;
    if (const auto status = ReadPlayerAttachmentGraph(read, body, after); status != Status::ok)
        return status;
    if (after != graph) return Status::changed;
    if (links.pending && (!attachment_frame.effects->valid() ||
        links.pending != attachment_frame.effects->count())) {
        links.block = PlayerLinkBlock::source;
        return Status::changed;
    }
    weapon = primary_slot;
    return Status::ok;
}

inline constexpr std::uint64_t kTrailEffectManager = 0x82B476E4;
inline constexpr std::uint32_t kTrailTextureOffset = 35768, kTrailTextureCount = 1000;

// The texture of a trail effect. Without one of its own it uses the default, at +464.
template<class Memory>
bool ReadTrailTextureName(const Memory& read, std::uint32_t textures, std::uint32_t handle,
                          std::uint32_t effect, Name& name) {
    if (handle == UINT32_MAX &&
        (!TrailGuestRange(effect, 468) || !read.Word(std::uint64_t{effect} + 464, handle)))
        return false;
    std::uint32_t entry, filename;
    return handle < kTrailTextureCount &&
           read.Word(std::uint64_t{textures} + kTrailTextureOffset + 4 * handle, entry) &&
           TrailGuestRange(entry, 12) && read.Word(std::uint64_t{entry} + 8, filename) &&
           ReadAssetName(read, filename, name) && name[0];
}

template<class Memory>
std::uint32_t ReadCampaignTrailTexture(const Memory& read, std::uint32_t textures,
                                       const std::array<std::string_view, 4>& catalog,
                                       std::uint32_t handle, std::uint32_t effect) {
    Name name{};
    if (!ReadTrailTextureName(read, textures, handle, effect, name)) return UINT32_MAX;
    const auto found = std::ranges::find(catalog, name_of(name));
    return found == catalog.end() ? UINT32_MAX : static_cast<std::uint32_t>(found - catalog.begin());
}

inline Matrix Compose(const Matrix& a, const Matrix& b) noexcept {
    Matrix out{};
    for (int row = 0; row < 4; ++row)
        for (int k = 0; k < 4; ++k)
            for (int i = 0; i < 4; ++i) out[4*row+k] += a[4*row+i] * b[4*i+k];
    return out;
}

inline bool InvertAffine(const Matrix& m, Matrix& out) noexcept {
    const auto minor = [&](int a, int b, int c, int d) {
        return double(m[a]) * m[d] - double(m[b]) * m[c];
    };
    const std::array<double, 9> adjugate{
        minor(5, 6, 9, 10), -minor(1, 2, 9, 10), minor(1, 2, 5, 6),
        -minor(4, 6, 8, 10), minor(0, 2, 8, 10), -minor(0, 2, 4, 6),
        minor(4, 5, 8, 9), -minor(0, 1, 8, 9), minor(0, 1, 4, 5),
    };
    const double determinant = m[0] * adjugate[0] + m[1] * adjugate[3] + m[2] * adjugate[6];
    if (!(std::abs(determinant) > 1e-12)) return false;
    out = {};
    for (int row = 0; row < 3; ++row)
        for (int k = 0; k < 3; ++k) {
            const double value = adjugate[3*row+k] / determinant;
            out[4*row+k] = static_cast<float>(value);
            out[12+k] -= static_cast<float>(m[12+row] * value);
        }
    out[15] = 1;
    return true;
}

constexpr std::uint8_t NextHeld(std::uint8_t banks) noexcept {
    return banks == UINT8_MAX ? banks : banks + 1;
}

// Give each missing weapon its matrix of the last world, carried by the same
// joint of the current body. One that lies loose keeps its place. Whatever
// cannot be placed is not drawn, and missing is always zero afterwards.
inline void HoldPlayerWeapons(const World* last, bool forever, World& world) noexcept {
    auto& parts = world.parts;
    auto missing = std::exchange(parts.missing, 0);
    if (!last || (!forever && last->held.equipment >= kMaxHeld)) missing = 0;
    for (; missing; missing &= missing - 1) {
        const auto i = std::countr_zero(missing);
        const auto bit = std::uint32_t{1} << i;
        const auto& old = last->parts;
        const auto joint = parts.weapon_joint[i];
        if (!(old.visible & bit) || old.identities[i] != parts.identities[i] ||
            old.weapon_joint[i] != joint) continue;
        auto placed = old.weapons[i];
        if (joint != UINT32_MAX) {
            Matrix inverse;
            if (!InvertAffine(Compose(old.matrices[joint], last->hero.sample.root), inverse)) continue;
            placed = Compose(Compose(placed, inverse),
                             Compose(parts.matrices[joint], world.hero.sample.root));
        }
        if (!bounded(placed)) continue;
        parts.weapons[i] = placed;
        parts.visible |= bit;
        world.held.equipment = NextHeld(last->held.equipment);
    }
    if (!world.weapon || !(parts.visible >> (world.weapon - 1) & 1))
        world.weapon = parts.visible ? std::countr_zero(parts.visible) + 1 : 0;
}

// The camera lists leave out a player that is drawn as a distant sprite. Its
// root is still published. 8229E898 takes this same decision.
template<class Memory>
bool IsDistantSprite(const Memory& read, const Step& step, std::uint32_t body) {
    const std::uint64_t graphic = body;
    bool sprites, drawn;
    std::uint32_t sprite;
    return ReadByte(read, graphic + 157, sprites) && sprites &&
           read.Word(graphic + 224, sprite) && !(sprite & 0x80000000u) &&
           ReadByte(read, graphic + 470 + step.bank, drawn) && drawn;
}

// Tie the graphics object to the actor and to the prepared rig.
template<class Memory>
Status FindPlayerBody(const Memory& read, const PlayerSpec& spec, const Objects& objects,
                      const Step& step, std::uint32_t& id, std::uint32_t& body) {
    if (!step.handle || !step.actor) return Status::no_player;
    if (spec.type < 1001 || spec.type > 1007) return Status::bad_handle;
    if (spec.type == kInphyyType ? spec.joints != kBody : !ValidPlayerLayout(spec))
        return Status::bad_skeleton;
    const std::uint64_t actor = step.actor;
    std::uint32_t handle, self, type, vtable;
    if (!read.Word(actor + 164, handle) || !read.Word(actor + 168, self) ||
        !read.Word(actor + 1104, type) || !read.Word(actor, vtable) ||
        !read.Word(actor + 16, id)) return Status::unreadable;
    if (handle != step.handle || self != step.actor || type != spec.type ||
        vtable != kPlayerVtables[spec.type - 1001]) return Status::bad_handle;

    std::uint32_t model, file, skeleton, joints;
    if (!objects.table || !Resolve(read, objects, id, body)) return Status::bad_receiver;
    if (!read.Word(std::uint64_t{body} + 144, model) ||
        !read.Word(std::uint64_t{body} + 220, skeleton)) return Status::unreadable;
    if (!model || !read.Word(std::uint64_t{model} + 16, file) ||
        !Named(read, file, name_of(UpperPlayerName(spec.model)))) return Status::bad_model;
    if (!skeleton || !read.Word(std::uint64_t{skeleton} + 12, joints) || joints != spec.joints ||
        !Named(read, std::uint64_t{skeleton} + 28, name_of(UpperPlayerName(spec.skeleton))))
        return Status::bad_skeleton;
    return Status::ok;
}

}  // namespace detail

// Fill presence, body and equipment. The world is valid with any result, which
// only explains the presence. The caller has filled the serial, the identity
// and the camera. last is null when its data cannot belong to this visit.
template<class Memory>
Status read_player(const Memory& reader, const PlayerSpec& spec, const UnitStep& units,
                   const detail::Step& step, const Stream& stream, const World* last,
                   World& world, Observed& obs, const PlayerAttachmentFrame& attachment_frame,
                   PlayerLinkObservation& links) {
    using namespace detail;
    auto& sample = world.hero.sample;
    auto& parts = world.parts;
    if (last && (last->player == Presence::absent || last->hero.sample.identity != step.handle))
        last = nullptr;
    const bool inphyy = spec.type == kInphyyType;
    auto* palette = inphyy ? sample.body.data() : parts.matrices.data();

    std::uint32_t id{}, body{};
    auto status = FindPlayerBody(reader, spec, units.objects, step, id, body);
    if (status == Status::ok) {
        if (!units.posed.Has(id)) {
            status = units.partial ? Status::unreadable : Status::no_pose;
        } else {
            status = ReadPose(reader, body, step.bank, sample.root, palette, spec.joints);
            if (status == Status::no_pose) status = Status::changed;  // Listed without a palette.
        }
    }

    if (status == Status::ok) {
        world.player = Presence::drawn;
    } else {
        Matrix root;
        bool live = false;
        const bool readable = body && units.published.Has(id) &&
            ReadMatrices(reader, std::uint64_t{body} + 16 + 64 * step.bank, &root, 1, live) && live;
        bool posed;
        if (status == Status::no_pose) {
            if (!readable || !IsDistantSprite(reader, step, body)) return status;
            world.player = Presence::distant;
            // At that distance an old pose is as good as a live one. Without
            // it the presenter uses the rest pose of the rig.
            posed = last && (last->player == Presence::drawn || last->held.player);
        } else {
            // Another model or another actor must never borrow the old pose.
            if (status != Status::unreadable && status != Status::not_finite &&
                status != Status::changed) return status;
            if (!last || last->player != Presence::drawn || last->held.player >= kMaxHeld)
                return status;
            world.player = Presence::drawn;
            posed = true;
        }
        sample.root = readable ? root : last->hero.sample.root;
        if (!posed) return status;
        const auto* source = inphyy ? last->hero.sample.body.data() : last->parts.matrices.data();
        std::copy_n(source, spec.joints, palette);
        world.held.player = NextHeld(last->held.player);
    }

    if (inphyy) {
        if (status != Status::ok) {
            world.weapon = last->weapon;
            return status;
        }
        ReadInphyyCloth(reader, units.objects, step, sample);
        world.weapon = ReadWeapon(reader, step);
        const auto trail = ReadTrail(reader, step, world.trail);
        if (trail_failed(trail)) world.trail = {};
        obs.trail_status = static_cast<std::uint32_t>(trail);
        obs.trail_kind = world.trail.kind;
        obs.trail_flags = world.trail.flags;
        obs.trail_life = world.trail.life;
        return status;
    }

    bool trusted = status == Status::ok &&
        ReadPlayerEquipment(reader, spec, step, units.objects, body, id,
                            static_cast<std::uint32_t>(world.camera), attachment_frame,
                            last ? last->parts.worn : 0, parts, world.weapon, links) == Status::ok;
    // Requests that D has not applied yet are only safe to ignore while the
    // equipment stays the same. Otherwise both weapons could appear at once.
    if (trusted && links.pending && !stream.continuous_equipment(world)) {
        links.block = PlayerLinkBlock::equipment;
        trusted = false;
    }
    if (!trusted) {
        parts.worn = parts.valid = parts.visible = parts.missing = 0;
        world.weapon = 0;
        if (last) {
            parts.worn = last->parts.worn;
            parts.missing = last->parts.visible;
            parts.identities = last->parts.identities;
            parts.weapon_joint = last->parts.weapon_joint;
            world.weapon = last->weapon;
        }
    }
    HoldPlayerWeapons(last, world.player == Presence::distant, world);
    return status;
}

}  // namespace n3::mission

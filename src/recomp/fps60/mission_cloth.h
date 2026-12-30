#pragma once

// By-value snapshot of a troop garment after the write-bank physics queue drains.
// Authored by djultra64.
#include "mission_player.h"
#include "mission_projectile.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <string_view>

namespace n3::mission::detail {

inline constexpr unsigned kClothOwners = 8;
inline constexpr unsigned kClothLinks = 12;
inline constexpr unsigned kClothJoints = 64;

struct ClothReadContext {
    explicit ClothReadContext(std::uint64_t identity) : camera_key(identity) {}

    std::uint64_t camera_key;
    std::uint32_t camera{}, owners{}, claims_count{};
    bool opened{}, failed{};
    ObjectSet color, graph_edits;
    std::array<std::uint32_t, 2> queue_range;
    struct Claim { std::uint32_t graphic, actor; };
    std::array<Claim, kClothOwners * kClothLinks> claims;
};

// Only the five audited pairs can opt into the physical palette.
inline bool KnownGarment(const UnitSpec& spec, const GarmentSpec& garment) {
    const auto model = name_of(garment.model);
    const auto skin = name_of(garment.skin);
    if (garment.variant || !garment.piece || garment.piece >= 32 ||
        !model.ends_with(".BM") || !skin.ends_with(".SKIN")) return false;
    // The V8 reader may omit the list for a single-choice piece.
    if (garment.piece < spec.skins.size()) {
        const auto& choices = spec.skins[garment.piece];
        if (!choices.empty() && (choices.size() != 1 || choices.front() != garment.skin)) return false;
    }
    return std::ranges::any_of(kGarments, [&](const GarmentLayout& entry) {
        return spec.kind == entry.kind && garment.joints.size() == entry.joints &&
               skin == entry.skin && model.substr(0, model.size() - 3) == skin.substr(0, skin.size() - 5);
    });
}

struct ClothOwner {
    std::uint32_t actor{}, id{}, skeleton{};
    PlayerAttachmentGraph graph{};
    std::uint32_t first{}, last{}, count{};
    std::array<std::uint32_t, kClothLinks> linked{};
    bool operator==(const ClothOwner&) const = default;
};

template<class Memory>
bool ReadClothOwner(const Memory& read, const UnitStep& step, const Member& member,
                    std::uint32_t body, ClothOwner& out) {
    const auto index = member.identity & 0xffffu;
    if (index >= step.actor_count) return false;
    std::array<std::uint32_t, 2> entry, self;
    if (!ReadWords(read, std::uint64_t{step.actors} + 12 * index, entry) ||
        entry[0] != member.identity || !entry[1]) return false;
    const auto actor = std::uint64_t{entry[1]};
    std::uint32_t squad, kind, actual, type, table, mesh;
    bool enabled, sprites;
    const auto object = std::uint64_t{body};
    if (!ReadWords(read, actor + 164, self) || self != entry ||
        !read.Word(actor + 820, squad) || squad != member.squad ||
        !read.Word(actor + 304, kind) || kind != member.kind ||
        !read.Word(actor + 16, out.id) || !step.published.Has(out.id) || !step.posed.Has(out.id) ||
        !Resolve(read, step.objects, out.id, actual) || actual != body ||
        !read.Word(object, table) || (table != 0x82050AE0 && table != 0x82051F88) ||
        !read.Word(object + 12, type) || type != 1 ||
        !read.Word(object + 148, mesh) || !mesh ||
        !ReadByte(read, object + 152, enabled) || !enabled ||
        !read.Word(object + 220, out.skeleton) || !out.skeleton ||
        !ReadByte(read, object + 157, sprites)) return false;
    if (sprites) {
        std::uint32_t sprite;
        bool billboard;
        if (!read.Word(object + 224, sprite) ||
            (!(sprite >> 31) && (!ReadByte(read, object + 470 + step.step.bank, billboard) || billboard)))
            return false;
    }
    if (ReadPlayerAttachmentGraph(read, body, out.graph) != Status::ok || !out.graph.count ||
        !read.Word(actor + 440, out.first) || !read.Word(actor + 444, out.last) ||
        !out.first || (out.first & 3) || out.last < out.first || (out.last - out.first) % 12)
        return false;
    out.count = (out.last - out.first) / 12;
    if (!out.count || out.count > out.linked.size()) return false;
    std::array<std::array<std::uint32_t, 3>, kClothLinks> records;
    if (!read.Copy(out.first, records.data(), out.count * sizeof(records[0]))) return false;
    for (std::size_t i = 0; i < out.count; ++i) out.linked[i] = std::byteswap(records[i][0]);
    out.actor = entry[1];
    return true;
}

struct ClothReceiver {
    std::uint32_t graphic{}, object{}, model{}, model_path{}, skin_id{}, skin{}, skin_path{}, skeleton{};
    bool hidden{};
    bool operator==(const ClothReceiver&) const = default;
};

template<class Memory>
bool ReadClothReceiver(const Memory& read, const UnitStep& step, std::uint32_t id,
                       std::uint32_t object, ClothReceiver& out) {
    const auto at = std::uint64_t{object};
    const auto engine = std::uint64_t{step.step.engine};
    std::uint32_t table;
    out.graphic = id;
    out.object = object;
    return read.Word(at, table) && table == 0x82051200 &&
           read.Word(at + 144, out.model) && out.model &&
           read.Word(std::uint64_t{out.model} + 16, out.model_path) && out.model_path &&
           read.Word(at + 4, out.skin_id) && out.skin_id < 3000 &&
           read.Word(engine + 51768 + 4 * out.skin_id, out.skin) && out.skin &&
           read.Word(out.skin, out.skin_path) && out.skin_path &&
           read.Word(at + 1380, out.skeleton) && out.skeleton &&
           ReadByte(read, at + 1417, out.hidden);
}

struct ClothModelTable {
    std::uint32_t submeshes{}, first{}, last{}, capacity{};
    bool operator==(const ClothModelTable&) const = default;
};

template<class Memory>
bool ReadClothModelTable(const Memory& read, std::uint32_t model, ClothModelTable& out) {
    const std::uint64_t at = model;
    std::array<std::uint32_t, 3> table;
    if (!read.Word(at + 20, out.submeshes) || out.submeshes != 2 ||
        !ReadWords(read, at + 152, table)) return false;
    out.first = table[0];
    out.last = table[1];
    out.capacity = table[2];
    return out.first && !(out.first & 3) && out.last >= out.first && out.capacity >= out.last &&
           (out.capacity - out.first) % 28 == 0;
}

template<class Memory>
bool MatchesClothJoints(const Memory& read, const ClothModelTable& table,
                        std::span<const Name> expected) {
    // The RC3 global table stores Xbox strings with a 16-byte inline buffer.
    constexpr std::size_t record_bytes = 28;
    if (expected.empty() || expected.size() > kClothJoints ||
        table.last - table.first != record_bytes * expected.size()) return false;
    using StringRecord = std::array<std::uint32_t, 7>;
    std::array<StringRecord, kClothJoints> strings;
    if (!read.Copy(table.first, strings.data(), expected.size() * record_bytes)) return false;
    for (std::size_t i = 0; i < expected.size(); ++i) {
        const auto wanted = name_of(expected[i]);
        const auto& record = strings[i];
        const auto length = std::byteswap(record[5]);
        const auto reserved = std::byteswap(record[6]);
        if (wanted.empty() || wanted.size() >= Name{}.size() || length != wanted.size() ||
            reserved < length) return false;
        Name storage;
        const char* text = reinterpret_cast<const char*>(record.data() + 1);
        if (reserved >= 16) {
            const auto pointer = std::byteswap(record[1]);
            if (!pointer || !read.Copy(pointer, storage.data(), length + 1)) return false;
            text = storage.data();
        }
        if (text[length] || !std::ranges::equal(wanted, std::span(text, length),
                [](char a, char b) { return a == Upper(b); })) return false;
    }
    return true;
}

struct ClothPoseSource {
    ClothModelTable table{};
    std::uint32_t serial{}, first{}, last{}, matrices{};
    bool operator==(const ClothPoseSource&) const = default;
};

template<class Memory>
bool ReadClothPoseSource(const Memory& read, const UnitStep& step, const ClothReceiver& part,
                         unsigned joints, ClothPoseSource& out) {
    if (!ReadClothModelTable(read, part.model, out.table) ||
        out.table.last - out.table.first != 28 * joints) return false;
    if (part.hidden) return true;
    const auto at = std::uint64_t{part.object};
    return read.Word(at + 1384, out.serial) && out.serial == step.step.serial &&
           read.Word(at + 964, out.first) && out.first && !(out.first & 3) &&
           read.Word(at + 968, out.last) && out.last >= out.first && out.last - out.first == 4 * joints &&
           read.Word(at + 376 + 4 * step.step.bank, out.matrices) && out.matrices && !(out.matrices & 3);
}

inline void DropCloth(ClothReadContext& context, ClothFrame& frame) {
    context.failed = true;
    frame.count = frame.used = 0;
}

inline std::uint64_t ClothGraphQueue(const Step& step) {
    return std::uint64_t{step.engine} + 66276 + 16 * step.bank + 4;
}

template<class Memory>
bool ReadClothGraphEdits(const Memory& read, const Step& step, ClothReadContext& context) {
    if (!ReadWords(read, ClothGraphQueue(step), context.queue_range)) return false;
    const auto [first, last] = context.queue_range;
    using Command = std::array<std::uint32_t, 5>;
    if (last < first || (!first && last) || (first & 3) ||
        (last - first) % sizeof(Command) || (last - first) / 4 > kVectorWords) return false;
    context.graph_edits = {};
    std::array<Command, 16> batch;
    for (std::uint64_t at = first; at < last;) {
        const auto count = std::min<std::size_t>(batch.size(), (last - at) / sizeof(Command));
        if (!read.Copy(at, batch.data(), count * sizeof(Command))) return false;
        for (const auto& command : std::span(batch).first(count)) {
            const auto op = std::byteswap(command[0]);
            if (op >= 16 && op <= 18) context.graph_edits.Add(std::byteswap(command[1]));
        }
        at += count * sizeof(Command);
    }
    return true;
}

template<class Memory>
void FinishCloth(const Memory& read, const UnitStep& step, ClothReadContext& context, ClothFrame& frame) {
    if (!context.opened || context.failed || !frame.count) return;
    std::uint32_t camera;
    std::array<std::uint32_t, 2> queue_range;
    if (!ResolveProjectileCamera(read, step, context.camera_key, camera) || camera != context.camera ||
        !ReadWords(read, ClothGraphQueue(step.step), queue_range) || queue_range != context.queue_range)
        DropCloth(context, frame);
}

template<class Memory>
void ReadCloth(const Memory& read, const UnitStep& step, const UnitSpec& spec, std::uint32_t body,
               const Member& member, std::uint32_t actor, ClothFrame& frame, ClothReadContext& context) {
    if (context.failed || spec.garments.empty() || spec.garments.size() > 2 ||
        !step.ready || step.step.bank > 1 || !body || member.kind != spec.kind || !member.joints ||
        frame.count > frame.parts.size() || frame.used > frame.palette.size() ||
        !std::ranges::all_of(spec.garments, [&](const GarmentSpec& g) { return KnownGarment(spec, g); }))
        return;
    if (spec.garments.size() == 2 && spec.garments[0].piece == spec.garments[1].piece) return;
    if (!context.opened) {
        context.opened = true;
        context.color = {};
        if (!ResolveProjectileCamera(read, step, context.camera_key, context.camera) ||
            !AddAll(read, std::uint64_t{context.camera} + 560 + 16 * step.step.bank, context.color) ||
            !ReadClothGraphEdits(read, step.step, context)) {
            DropCloth(context, frame);
            return;
        }
    }

    ClothOwner owner{};
    if (!ReadClothOwner(read, step, member, body, owner) || !context.color.Has(owner.id) ||
        context.graph_edits.Has(owner.id)) return;
    if (++context.owners > kClothOwners) {
        DropCloth(context, frame);
        return;
    }

    std::array<ClothReceiver, 2> matches{};
    std::array<bool, 2> ambiguous{};
    const auto children = std::span(owner.graph.children).first(owner.graph.count);
    for (const auto id : std::span(owner.linked).first(owner.count)) {
        if ((id >> 31) || id == owner.id || std::ranges::find(children, id) == children.end()) continue;
        std::uint32_t object, type;
        if (!Resolve(read, step.objects, id, object) ||
            !read.Word(std::uint64_t{object} + 12, type)) return;
        if (type != kClothObject) continue;
        std::uint32_t model, path;
        if (!read.Word(std::uint64_t{object} + 144, model)) return;
        if (!model) continue;
        Name model_name{};
        if (!read.Word(std::uint64_t{model} + 16, path) || !ReadAssetName(read, path, model_name)) return;
        const auto match = std::ranges::find(spec.garments, model_name, &GarmentSpec::model);
        if (match == spec.garments.end()) continue;
        const auto slot = static_cast<std::size_t>(match - spec.garments.begin());
        ClothReceiver receiver{};
        Name skin_name{};
        if (!ReadClothReceiver(read, step, id, object, receiver) ||
            receiver.model != model || receiver.model_path != path || receiver.skeleton != owner.skeleton ||
            !ReadAssetName(read, receiver.skin_path, skin_name) || skin_name != match->skin) {
            ambiguous[slot] = true;
            continue;
        }
        const auto claims = std::span(context.claims).first(context.claims_count);
        const auto claim = std::ranges::find(claims, id, &ClothReadContext::Claim::graphic);
        if (claim != claims.end()) {
            if (claim->actor == actor) continue;
            DropCloth(context, frame);
            return;
        }
        if (context.claims_count >= context.claims.size()) {
            DropCloth(context, frame);
            return;
        }
        context.claims[context.claims_count++] = {id, actor};
        if (matches[slot].object) ambiguous[slot] = true;
        matches[slot] = receiver;
    }

    std::array<ClothPart, 2> pending;
    unsigned count = 0;
    auto used = frame.used;
    for (std::size_t i = 0; i < spec.garments.size(); ++i) {
        const auto& part = matches[i];
        const auto& garment = spec.garments[i];
        if (ambiguous[i] || !part.object || frame.count + count >= frame.parts.size()) continue;
        const auto joints = static_cast<unsigned>(garment.joints.size());
        if (!part.hidden && joints + 1 > frame.palette.size() - used) continue;
        const auto at = std::uint64_t{part.object};
        bool independent, enabled;
        ClothPoseSource source{};
        if (!ReadByte(read, at + 155, independent) || independent ||
            !ReadByte(read, at + 152, enabled) || (!part.hidden && !enabled) ||
            !ReadClothPoseSource(read, step, part, joints, source) ||
            !MatchesClothJoints(read, source.table, garment.joints)) continue;
        if (!part.hidden && ReadPose(read, part.object, step.step.bank, frame.palette[used],
                                    frame.palette.data() + used + 1, joints) != Status::ok) continue;

        std::uint32_t object_after;
        ClothReceiver after{};
        ClothPoseSource source_after{};
        if (!Resolve(read, step.objects, part.graphic, object_after) || object_after != part.object ||
            !ReadClothReceiver(read, step, part.graphic, object_after, after) || after != part ||
            !ReadByte(read, at + 155, independent) || independent ||
            !ReadByte(read, at + 152, enabled) || (!part.hidden && !enabled) ||
            !ReadClothPoseSource(read, step, part, joints, source_after) || source_after != source) continue;
        pending[count++] = {actor, garment.piece, part.graphic, part.hidden ? 0u : used,
                            part.hidden ? 0u : joints, part.hidden};
        if (!part.hidden) used += joints + 1;
    }

    ClothOwner after{};
    if (!count || !ReadClothOwner(read, step, member, body, after) || after != owner) return;
    std::copy_n(pending.begin(), count, frame.parts.begin() + frame.count);
    frame.count += count;
    frame.used = used;
}

}  // namespace n3::mission::detail

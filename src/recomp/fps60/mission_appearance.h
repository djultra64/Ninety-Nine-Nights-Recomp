#pragma once

#include "mission_player.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace n3::mission::detail {

// Reset once per U snapshot. Reuse each SKIN name, including a failed lookup,
// only in that snapshot. The registry can recycle its IDs between snapshots.
class SkinBank {
public:
    void reset() noexcept { visited_.reset(); }

    // The caller has resolved object and verified its published root in step.
    template<class Memory>
    void read(const Memory& reader, const UnitStep& step, const UnitSpec& spec,
              std::uint32_t object, Member& member) noexcept {
        member.variants.fill(0);
        if (!step.ready || !step.step.engine || !object || spec.skins.empty() ||
            spec.skins.size() > member.variants.size()) return;

        if (!spec.skins.front().empty()) {
            std::uint32_t id;
            if (reader.Word(std::uint64_t{object} + 4, id)) {
                if (const auto* skin = lookup(reader, step.step.engine, id, spec))
                    member.variants.front() = skin->body;
            }
        }

        const auto pieces = std::span(spec.skins).subspan(1);
        if (std::ranges::none_of(pieces, [](const auto& names) { return names.size() > 1; }))
            return;

        // Linked children may be drawn through their parent with no entry of
        // their own in the camera/root lists. The graph is state of the parent,
        // edited when a child is attached or detached, so it also holds for a
        // parent the camera lists omit, such as one replaced by its far
        // billboard. Require the parent published in this bank and use only its
        // direct children as they stand at this step.
        const std::uint64_t body = object;
        std::uint32_t id, type, count;
        std::array<std::uint32_t, 12> children;
        if (!reader.Word(body + 8, id) || !step.published.Has(id) ||
            !reader.Word(body + 12, type) || type != 1 ||
            !reader.Word(body + 544, count) || !count || count > children.size() ||
            !reader.Copy(body + 548, children.data(), count * sizeof(children[0]))) return;

        std::array<std::uint8_t, 32> choices{};
        std::uint32_t matched = 0, ambiguous = 0;
        for (const auto word : std::span(children).first(count)) {
            const auto child_id = std::byteswap(word);
            if (child_id >> 31) continue;  // Not an object ID in the draw loop.
            std::uint32_t child, model, skin_id;
            bool enabled;
            if (child_id == id || !Resolve(reader, step.objects, child_id, child) ||
                !ReadByte(reader, std::uint64_t{child} + 152, enabled)) return;
            if (!enabled) continue;
            if (!reader.Word(std::uint64_t{child} + 144, model)) return;
            if (!model) continue;
            if (!reader.Word(std::uint64_t{child} + 4, skin_id)) return;
            if (skin_id == UINT32_MAX) continue;

            const auto* skin = lookup(reader, step.step.engine, skin_id, spec);
            if (!skin) return;
            const auto candidates = skin->child_pieces;
            if (!candidates) continue;
            ambiguous |= matched & candidates;
            matched |= candidates;
            if (skin->child && std::has_single_bit(candidates)) {
                choices[std::countr_zero(candidates)] = skin->child;
            } else {
                ambiguous |= candidates;
            }
        }

        // Commit the accessory choices after checking the whole list. Multiple
        // live objects or multiple catalog entries for a piece leave it at zero.
        auto unique = matched & ~ambiguous;
        while (unique) {
            const auto piece = std::countr_zero(unique);
            member.variants[piece] = choices[piece];
            unique &= unique - 1;
        }
    }

private:
    static constexpr std::size_t kSkinSlots = 3000;
    static constexpr std::uint64_t kSkinTable = 51768;  // 8224F968, relative to the engine.
    static constexpr std::size_t kVariantLimit = 64;

    struct Variant {
        bool listed{};
        std::uint8_t ordinal{};
    };

    struct CachedSkin {
        Name name{};
        const UnitSpec* spec{};
        std::uint32_t child_pieces{};
        std::uint8_t body{}, child{};
    };

    static Variant match(std::span<const Name> names, std::string_view wanted) noexcept {
        if (names.size() < 2 || names.size() > kVariantLimit) return {};
        Variant result;
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (name_of(names[i]) != wanted) continue;
            if (result.listed) return {true, 0};
            result = {true, static_cast<std::uint8_t>(i + 1)};
        }
        return result;
    }

    template<class Memory>
    const CachedSkin* lookup(const Memory& reader, std::uint32_t engine, std::uint32_t id,
                             const UnitSpec& spec) noexcept {
        if (id >= kSkinSlots) return nullptr;
        auto& skin = cache_[id];
        if (!visited_[id]) {
            visited_.set(id);
            skin = {};
            std::uint32_t entry, path;
            if (!reader.Word(std::uint64_t{engine} + kSkinTable + 4 * id, entry) || !entry ||
                !reader.Word(entry, path) || !ReadAssetName(reader, path, skin.name) ||
                !name_of(skin.name).ends_with(".SKIN")) skin.name = {};
        }

        const auto name = name_of(skin.name);
        if (name.empty()) return nullptr;
        if (skin.spec != &spec) {
            skin.spec = &spec;
            skin.body = match(spec.skins.front(), name).ordinal;
            skin.child_pieces = 0;
            skin.child = 0;
            for (std::size_t i = 1; i < spec.skins.size(); ++i) {
                const auto variant = match(spec.skins[i], name);
                if (!variant.listed) continue;
                skin.child_pieces |= std::uint32_t{1} << i;
                skin.child = variant.ordinal;
            }
        }
        return &skin;
    }

    std::array<CachedSkin, kSkinSlots> cache_{};
    std::bitset<kSkinSlots> visited_{};
};

}  // namespace n3::mission::detail

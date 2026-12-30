#pragma once

#include "battle.h"

#include <array>
#include <span>

namespace n3::vk_scene {

// Diagnostics on the presenter only. Count appearances in the rendered
// roster. Distinguishing a spawn from a return to view requires game events.
struct PopulationChange {
    std::uint64_t visit{}, time{};
    std::uint32_t formations{}, arrivals{}, departures{}, joined{}, left{};
    std::uint32_t first_group{};  // One based, zero if no new squad.
};

class Population {
    struct Slot {
        std::uint32_t group, squad, slot, identity;
    };
    std::array<Slot, mission::kMaxUnits> last_;
    std::size_t size_{};
    PopulationChange previous_{};

public:
    PopulationChange sample(const mission::Stream& stream, const Picture& frame) noexcept {
        // source_ns names the *right* endpoint even while the roster on
        // screen still belongs to the previous update. Cuts name one state.
        for (unsigned back = 0; back < stream.depth(); ++back) {
            if (stream.ago(back).hero.time_ns != frame.source_ns) continue;
            if (frame.fraction_ns < mission::kStepNs) ++back;
            if (back < stream.depth()) return change(stream.ago(back));
            break;
        }
        return {};
    }

private:
    PopulationChange change(const mission::World& world) noexcept {
        PopulationChange now{world.session, world.hero.time_ns};
        const bool compare = previous_.visit == now.visit;
        if (compare && previous_.time == now.time) return previous_;
        // Stream publishes a bounded roster in order. Each group has one squad
        // per bank. Projectile IDs use separate groups beyond all soldiers.
        const auto roster = std::span(world.units).first(world.size);
        const auto old = std::span(last_).first(compare ? size_ : 0);
        std::size_t from = 0, common = 0, same_groups = 0;
        std::size_t count = 0;
        std::uint32_t last_group = 0;
        for (const auto& m : roster) {
            if (mission::rigid_effect_kind(m.kind)) continue;
            while (from < old.size() && old[from].group < m.group) ++from;
            const bool same = from < old.size() && old[from].group == m.group &&
                              old[from].squad == m.squad;
            if (!count || last_group != m.group) {
                last_group = m.group;
                ++now.formations;
                if (same) ++same_groups;
                else if (compare && !now.first_group) now.first_group = m.group + 1;
            }
            if (same) {
                while (from < old.size() && old[from].group == m.group && old[from].slot < m.slot)
                    ++from;
                if (from < old.size() && old[from].group == m.group &&
                    old[from].slot == m.slot && old[from].identity == m.identity) ++common;
            }
            ++count;
        }
        if (compare) {
            now.arrivals = now.formations - same_groups;
            now.departures = previous_.formations - same_groups;
            now.joined = static_cast<std::uint32_t>(count - common);
            now.left = static_cast<std::uint32_t>(size_ - common);
        }
        size_ = 0;
        for (const auto& m : roster) {
            if (!mission::rigid_effect_kind(m.kind))
                last_[size_++] = {m.group, m.squad, m.slot, m.identity};
        }
        previous_ = {now.visit, now.time, now.formations};
        return now;
    }
};

}  // namespace n3::vk_scene

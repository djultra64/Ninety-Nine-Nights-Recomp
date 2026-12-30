#pragma once

#include "mission_unit.h"

#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <mutex>

namespace n3::mission {

// On U, the owner of a linked effect dispatches 511 or 512 while both
// actor and effect are still live. Keep the exact command it appended to
// U's private vector. D can be one bank behind at ready, so R alone cannot
// identify the child or certify the source of a change to the body graph.
class EffectLinks {
    struct Request {
        std::uint32_t engine{}, bank{}, actor{}, owner{}, parent{}, child{};
        std::uint32_t index{}, kind{}, joint{}, revision{};
        bool removal{};
    };

    // An object slot can be reused. Mark both sides of its destruction, even
    // when the destructor runs on another thread. No guest pointer is retained
    // beyond the enclosing update or dereferenced by the presentation thread.
    inline static std::array<std::atomic<std::uint32_t>, detail::kObjectCapacity> revisions_{};
    std::array<Request, 12> entries_;
    std::uint32_t count_{}, fault_{};

    template<class Memory>
    static bool commands(const Memory& read, const Request& entry, std::uint32_t& first,
                         std::uint32_t& count) noexcept {
        const auto queue = std::uint64_t{entry.engine} + 66276 + 16 * entry.bank;
        std::uint32_t end;
        if (!read.Word(queue + 4, first) || !read.Word(queue + 8, end) || (first & 3) ||
            end < first || (!first && end) || (end - first) % 20 ||
            (end - first) / 4 > detail::kVectorWords) return false;
        count = (end - first) / 20;
        return true;
    }

    static bool current(const Request& entry) noexcept {
        return revisions_[entry.child].load(std::memory_order_acquire) == entry.revision;
    }

 public:
    // D releases this before returning the bank. U only ever tries it and
    // only around the player copy for an update containing a linked effect.
    // No callback or signal of the guest runs with the U guard held.
    inline static std::mutex drawing;
    static constexpr std::uint32_t attach = 0x822151C8, detach = 0x8221562C;

    void clear() noexcept { count_ = fault_ = 0; }

    static void retiring(std::uint32_t id) noexcept {
        if (id < revisions_.size()) revisions_[id].fetch_add(1, std::memory_order_acq_rel);
    }

    void removal(std::uint32_t engine, std::uint32_t child) noexcept {
        for (std::uint32_t i = 0; i < count_; ++i)
            if (auto& e = entries_[i]; e.engine == engine && e.kind == 17 && e.child == child)
                e.removal = true;
    }

    template<class Memory, class Dispatch>
    void observe(const Memory& read, std::uint32_t caller, std::uint32_t effect,
                 std::uint32_t engine, std::uint32_t parent, std::uint32_t message,
                 std::uint32_t arg0, std::uint32_t arg1, std::uint32_t arg2, Dispatch dispatch) {
        const bool adding = caller == attach;
        Request entry{};
        entry.engine = engine;
        entry.parent = parent;
        entry.kind = adding ? 16u : 17u;
        entry.child = adding ? arg1 : arg0;
        entry.joint = adding ? arg0 : UINT32_MAX;
        std::uint32_t target, actor, actor_id, mode, child;
        const auto record = std::uint64_t{effect};
        if (message != (adding ? 511u : 512u) || !engine || !effect ||
            !detail::ReadPlayerPair(read, entry.owner, actor) ||
            !read.Word(std::uint64_t{actor} + 16, actor_id) || actor_id != parent ||
            !read.Word(record + 96, target) || target != actor) return dispatch();
        entry.actor = actor;
        const auto skip = [&](std::uint32_t code) {
            if (!fault_) fault_ = code;
            return dispatch();
        };
        std::uint32_t owner, first, joint, active_engine;
        if (count_ >= entries_.size() || entry.child < 10 || entry.child >= revisions_.size() ||
            parent == entry.child || parent >= revisions_.size() || arg2 || (!adding && arg1) ||
            !read.Word(detail::kEngine, active_engine) || active_engine != engine ||
            !read.Word(record, mode) || mode != 1 ||
            !read.Word(record + 84, child) || child != entry.child ||
            (adding && (!read.Word(record + 88, joint) || joint != entry.joint)) ||
            !read.Word(record + 92, owner) || owner != entry.owner ||
            !read.Word(detail::kWriteBank, entry.bank) || entry.bank > 1) return skip(1);
        // Only U's own record and command queue are observed here. Resolve
        // the child under the guard at ready instead of racing D's destructor.
        entry.revision = revisions_[entry.child].load(std::memory_order_acquire);
        if (entry.revision & 1) return skip(2);
        if (!commands(read, entry, first, entry.index)) return skip(4);
        dispatch();
        std::uint32_t count;
        if (!current(entry) || count_ >= entries_.size() || !commands(read, entry, first, count) ||
            count != entry.index + 1) {
            fault_ = 5;
            return;
        }
        // The vector can move during the call. Its old size is the stable index.
        std::array<std::uint32_t, 4> cmd;
        if (!read.Copy(std::uint64_t{first} + 20 * entry.index, cmd.data(), sizeof(cmd)) ||
            std::byteswap(cmd[0]) != entry.kind || std::byteswap(cmd[1]) != parent ||
            std::byteswap(cmd[2]) != arg0 || (adding && std::byteswap(cmd[3]) != arg1)) {
            fault_ = 6;
            return;
        }
        entries_[count_++] = entry;
    }

    bool confirms(const detail::Step& step, std::uint32_t index, std::uint32_t parent,
                  std::uint32_t kind, std::uint32_t id, std::uint32_t joint) const noexcept {
        if (fault_) return false;
        for (std::uint32_t i = 0; i < count_; ++i) {
            const auto& e = entries_[i];
            if (e.engine == step.engine && e.bank == step.bank &&
                e.owner == step.handle && e.actor == step.actor && e.index == index &&
                e.parent == parent && e.kind == kind && e.child == id && e.joint == joint)
                return current(e);
        }
        return false;
    }

    bool retires(std::uint32_t id) const noexcept {
        for (std::uint32_t i = 0; i < count_; ++i)
            if (entries_[i].child == id && entries_[i].removal) return true;
        return false;
    }

    bool valid() const noexcept {
        for (std::uint32_t i = 0; i < count_; ++i)
            if (!current(entries_[i])) return false;
        return !fault_;
    }
    std::uint32_t count() const noexcept { return count_; }
    std::uint32_t fault() const noexcept { return fault_; }
};

}  // namespace n3::mission

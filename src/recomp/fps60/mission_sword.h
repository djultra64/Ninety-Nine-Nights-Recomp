#pragma once

#include "mission_player.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace n3::mission {

// One batch belongs to the outer mission update. All guest addresses stay here.
class SwordCapture {
    using Word = std::uint32_t;
    using Address = std::uint64_t;
    using Points = std::array<Word, 12>;
    static_assert(sizeof(Points) == 48);

    static constexpr Word kHandReturn = 0x8209CCDC;
    static constexpr Word kDeferredReturn = 0x820B9830;
    static constexpr Word kSwordEmitterTable = 0x8204FA48;
    static constexpr Word kDeferredPair = 2;  // Ordered markers 3 and 1.
    static constexpr Address kQueueOffset = 144496;

    struct Source {
        Word engine{}, bank{}, actor{}, handle{}, type{};
    };

    struct Receipt {
        SwordSegment segment{};
        Source source{};
        Word manager{}, effect{}, ordinal{};
        Points raw{};
    };

    struct Vector {
        Word begin{}, count{};
    };

public:
    enum Fault : Word {
        actor_identity = 1u << 0,
        signal_source  = 1u << 1,
        signal_window  = 1u << 2,
        emitter_source = 1u << 3,
        weapon_source  = 1u << 4,
        point_source   = 1u << 5,
        vector_before  = 1u << 6,
        vector_after   = 1u << 7,
        emitter_style  = 1u << 8,
        texture_name   = 1u << 9,
        batch_capacity = 1u << 10,
        ready_identity = 1u << 11,
        ready_record   = 1u << 12,
    };

    struct Call {
        Word caller, manager, emitter, data, stack;
        Word actor, event, frame, channel, marker0, marker1;
        bool zero_tail;
    };

    class Pending {
        friend class SwordCapture;
        Receipt receipt_{};
        Word texture_{};
        bool valid_{}, style_{};
    };

    void begin_update(bool game_update) noexcept {
        clear();
        active_ = game_update;
    }

    void clear() noexcept {
        active_ = false;
        count_ = 0;
        observation_ = {};
    }

    [[nodiscard]] bool observes(Address caller) const noexcept {
        return active_ && (caller == kHandReturn || caller == kDeferredReturn);
    }

    template<class Memory>
    [[nodiscard]] Pending before(const Memory& read, const Call& call) noexcept {
        Pending pending;
        if (!observes(call.caller) || !call.actor) return pending;

        Word handle, player, type;
        if (!detail::ReadPlayerPair(read, handle, player) || player != call.actor ||
            !read.Word(Address{player} + 1104, type) || !supported(type))
            return pending;

        ++observation_.seen;
        auto& receipt = pending.receipt_;
        auto& source = receipt.source;
        auto& segment = receipt.segment;
        source.actor = player;
        source.handle = handle;
        source.type = type;
        if (!player_source(read, source))
            return reject_before(actor_identity);

        segment.channel = call.channel;
        segment.mode = call.caller == kDeferredReturn;
        segment.emitter = call.emitter;
        if (!read_signal(read, call, segment))
            return reject_before(signal_source);
        const float frame = segment.signal.cursor - float(segment.signal.start);
        if (!(frame >= 0 && frame < float(segment.signal.duration)) ||
            call.frame != static_cast<Word>(frame))
            return reject_before(signal_window);

        Word channel_emitter;
        if (call.channel > 1 || (segment.mode && (type != 1005 || call.channel != 0)) ||
            !read.Word(Address{player} + 644 + 4 * call.channel, channel_emitter) ||
            channel_emitter != call.emitter ||
            !resolve_emitter(read, call.emitter, receipt.manager, receipt.effect) ||
            receipt.manager != call.manager)
            return reject_before(emitter_source);

        if (!read_weapon(read, call, source, segment))
            return reject_before(weapon_source);
        if (!call.zero_tail || !call.stack || call.data != Address{call.stack} + 112 ||
            (call.data & 3u) || !read.Copy(call.data, receipt.raw.data(), sizeof(Points)) ||
            !decode_points(receipt.raw, segment))
            return reject_before(point_source);

        Vector before;
        if (!read_vector(read, receipt.effect, source.bank, before))
            return reject_before(vector_before);
        receipt.ordinal = before.count;
        pending.style_ = read_style(read, receipt.effect, segment.signal, pending.texture_);
        pending.valid_ = true;
        return pending;
    }

    template<class Memory>
    void after(const Memory& read, const Pending& pending, Word result) noexcept {
        if (!active_ || !pending.valid_) return;
        const auto& receipt = pending.receipt_;
        Word bank;
        Vector vector;
        if (result != 1 || !read.Word(detail::kWriteBank, bank) || bank != receipt.source.bank ||
            !read_record(read, receipt, vector) || vector.count != receipt.ordinal + 1) {
            reject(observation_, vector_after);
            return;
        }

        ++observation_.appended;
        if (!pending.style_) {
            reject(observation_, emitter_style);
            return;
        }

        const auto catalog = detail::CampaignTrailTextures(receipt.source.type);
        const auto kind = detail::ReadCampaignTrailTexture(
            read, receipt.source.engine, catalog, pending.texture_, receipt.effect);
        if (kind >= catalog.size() || catalog[kind].empty()) {
            reject(observation_, texture_name);
            return;
        }
        if (count_ == receipts_.size()) {
            reject(observation_, batch_capacity);
            return;
        }

        auto& kept = receipts_[count_++];
        kept = receipt;
        kept.segment.signal.kind = kind;
        kept.segment.signal.flags = kTrailValid | kTrailActive;
    }

    // The caller has accepted the step with its player, and checks the bank
    // again after this.
    template<class Memory>
    void publish(const Memory& read, const detail::Step& step, Word type,
                 SwordBatch& batch, SwordObservation& obs) noexcept {
        batch.count = 0;
        obs = {};
        if (!active_) return;
        active_ = false;  // Ready can offer this update only once.
        obs = observation_;
        if (!count_) return;

        for (Word i = 0; i < count_; ++i) {
            const auto& receipt = receipts_[i];
            const auto& source = receipt.source;
            if (source.engine != step.engine || source.bank != step.bank ||
                source.actor != step.actor || source.handle != step.handle || source.type != type) {
                reject(obs, ready_identity);
                continue;
            }
            Vector vector;
            if (!read_record(read, receipt, vector)) {
                reject(obs, ready_record);
                continue;
            }
            batch.segments[batch.count++] = receipt.segment;
            obs.material_mask |= Word{1} << receipt.segment.signal.kind;
            obs.deferred += receipt.segment.mode;
        }
    }

private:
    static constexpr bool supported(Word type) noexcept {
        return type == 1001 || type == 1003 || type == 1005 || type == 1006;
    }

    static void reject(SwordObservation& obs, Fault fault) noexcept {
        ++obs.rejected;
        obs.fault |= fault;
    }

    Pending reject_before(Fault fault) noexcept {
        reject(observation_, fault);
        return {};
    }

    template<class Memory>
    static bool player_source(const Memory& read, Source& source) noexcept {
        const Address actor = source.actor;
        Word handle, self, table;
        return detail::TrailGuestRange(actor, 1108) && !(actor & 3u) &&
               read.Word(detail::kEngine, source.engine) && source.engine &&
               read.Word(detail::kWriteBank, source.bank) && source.bank <= 1 &&
               read.Word(actor + 164, handle) && handle == source.handle &&
               read.Word(actor + 168, self) && self == source.actor &&
               read.Word(actor, table) && table == detail::kPlayerVtables[source.type - 1001];
    }

    template<class Memory>
    static bool read_signal(const Memory& read, const Call& call,
                            SwordSegment& segment) noexcept {
        auto& signal = segment.signal;
        detail::TrailClipEvents events{};
        if (detail::ReadTrailClip<true>(read, call.actor, signal, events) != TrailStatus::active ||
            !events.count || call.event < events.list)
            return false;
        const Word offset = call.event - events.list;
        if (offset % 20 || offset / 20 >= events.count)
            return false;
        signal.signal = offset / 20;

        const Address event = call.event;
        Word kind, count, params, retained;
        if (!read.Word(event, signal.start) || signal.start >= detail::kMaxFrames ||
            !read.Word(event + 4, kind) || kind != detail::kTrailType ||
            !read.Word(event + 12, count) || count < 10 || count > detail::kMaxParameters ||
            !read.Word(event + 16, params) || (params & 3u) ||
            !detail::TrailGuestRange(params, 10 * sizeof(Word)) ||
            !read.Word(params, signal.duration) || !signal.duration ||
            signal.duration > detail::kMaxFrames - signal.start)
            return false;
        return !segment.mode ||
               (read.Word(Address{call.actor} + 1580, retained) && retained == call.event);
    }

    template<class Memory>
    static bool read_weapon(const Memory& read, const Call& call, const Source& source,
                            SwordSegment& segment) noexcept {
        const Address actor = source.actor;
        Word first, last, slot;
        if (!read.Word(actor + 456, first) || !read.Word(actor + 460, last) ||
            !read.Word(actor + 468, slot) || (first & 3u) || first >= last ||
            (last - first) % 24 || (last - first) / 4 > detail::kVectorWords ||
            !detail::TrailGuestRange(first, last - first) || slot >= (last - first) / 24 ||
            !read.Word(Address{first} + 24 * Address{slot} + 4, segment.weapon))
            return false;

        const Address engine = source.engine;
        detail::Objects objects{};
        Word object, type, table, model, markers, begin, end;
        if (!read.Word(engine + 66268, objects.count) || objects.count > detail::kObjectCapacity ||
            !read.Word(engine + 66272, objects.table) || (objects.table & 3u) ||
            !detail::TrailGuestRange(objects.table, 4 * Address{objects.count}) ||
            !detail::Resolve(read, objects, segment.weapon, object) ||
            !read.Word(Address{object} + 12, type) || type != 0 ||
            !read.Word(object, table) || (table != 0x820512B0 && table != 0x82051A20) ||
            !read.Word(Address{object} + 144, model) || !detail::TrailGuestRange(model, 104) ||
            !read.Word(Address{model} + 88, markers) ||
            !read.Word(Address{model} + 96, begin) || !read.Word(Address{model} + 100, end) ||
            (begin & 3u) || begin >= end || (end - begin) % 12 ||
            !detail::TrailGuestRange(begin, end - begin) ||
            call.marker0 < begin || call.marker1 < begin ||
            call.marker0 >= end || call.marker1 >= end ||
            (call.marker0 - begin) % 12 || (call.marker1 - begin) % 12)
            return false;

        const Word a = (call.marker0 - begin) / 12;
        const Word b = (call.marker1 - begin) / 12;
        if (a >= markers || b >= markers) return false;
        if (segment.mode) {
            segment.marker = kDeferredPair;
            return a == 3 && b == 1;
        }
        if ((a != 0 && a != 2) || b != a + 1) return false;
        segment.marker = a / 2;
        if (source.type == 1005) return segment.marker == call.channel;
        return !segment.marker && (source.type == 1006 ? slot == call.channel : !call.channel);
    }

    template<class Memory>
    static bool resolve_emitter(const Memory& read, Word id, Word& manager, Word& effect) noexcept {
        Word count, table, vtable;
        return read.Word(detail::kTrailEffectManager, manager) &&
               detail::TrailGuestRange(manager, 140) &&
               read.Word(Address{manager} + 136, count) && count <= INT32_MAX && id < count &&
               read.Word(Address{manager} + 4, table) && !(table & 3u) &&
               detail::TrailGuestRange(table, 4 * Address{count}) &&
               read.Word(Address{table} + 4 * Address{id}, effect) && !(effect & 3u) &&
               detail::TrailGuestRange(effect, kQueueOffset + 32) &&
               read.Word(effect, vtable) && vtable == kSwordEmitterTable;
    }

    template<class Memory>
    static bool read_vector(const Memory& read, Word effect, Word bank, Vector& vector) noexcept {
        const Address header = Address{effect} + kQueueOffset + 16 * bank;
        Word end, reserve;
        if (!read.Word(header + 4, vector.begin) || !read.Word(header + 8, end) ||
            !read.Word(header + 12, reserve))
            return false;
        if (!vector.begin) return !end && !reserve;
        if ((vector.begin & 3u) || end < vector.begin || reserve < end ||
            (end - vector.begin) % sizeof(Points) || (reserve - vector.begin) % sizeof(Points))
            return false;
        vector.count = (end - vector.begin) / sizeof(Points);
        return true;
    }

    template<class Memory>
    static bool read_record(const Memory& read, const Receipt& receipt, Vector& vector) noexcept {
        Word manager, effect;
        Points copy;
        return resolve_emitter(read, receipt.segment.emitter, manager, effect) &&
               manager == receipt.manager && effect == receipt.effect &&
               read_vector(read, effect, receipt.source.bank, vector) &&
               receipt.ordinal < vector.count &&
               read.Copy(Address{vector.begin} + sizeof(Points) * Address{receipt.ordinal},
                         copy.data(), sizeof(copy)) && copy == receipt.raw;
    }

    static bool decode_points(const Points& raw, SwordSegment& segment) noexcept {
        std::size_t component = 0;
        for (auto& point : segment.points) {
            for (float& value : point) {
                const Word bits = std::byteswap(raw[component++]);
                // A floating-point finiteness check can disappear under fast-math.
                if ((bits & 0x7F800000u) == 0x7F800000u) return false;
                value = std::bit_cast<float>(bits);
            }
        }
        return true;
    }

    template<class Memory>
    static bool read_style(const Memory& read, Word effect, TrailSignal& signal,
                           Word& texture) noexcept {
        float life;
        const Address address = effect;
        if (!detail::ReadFloat(read, address + 388, life) || !(life > 0) ||
            !read.Word(address + 396, texture))
            return false;
        const float bounded = life >= 100.0f ? 100.0f : life;
        const auto steps = static_cast<Word>(bounded);
        signal.life = steps ? steps : 1u;
        for (std::size_t i = 0; i < signal.rgb.size(); ++i) {
            auto& value = signal.rgb[i];
            if (!detail::ReadFloat(read, address + 328 + 4 * i, value) || value < 0 || value > 1)
                return false;
        }
        return true;
    }

    std::array<Receipt, kArcCount> receipts_{};
    SwordObservation observation_{};
    Word count_{};
    bool active_{};
};

inline thread_local SwordCapture sword_capture;

}  // namespace n3::mission

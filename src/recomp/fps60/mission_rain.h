#pragma once

// Read-only observation of RC3's class-32 vertex submission.
// Authored by djultra64.
namespace n3::mission::weather::rain {

struct Capture {
    Context& ctx;

    explicit Capture(Context& context) : ctx(context) {}

    template <class Memory>
    void reserve(const Memory& read, std::uint32_t host, std::uint32_t primitive,
                 std::uint32_t vertices, std::uint32_t stride, std::uint32_t out) {
        if (phase_ != Phase::idle) {
            reject_order(OrderDetail::sequence);
            return;
        }
        if (!host || host != ctx.host || !ctx.device ||
            !read.Word(std::uint64_t{host} + 16, device_) || device_ != ctx.device) {
            reject(Fault::binding);
            return;
        }
        if (primitive != 4 || stride != kStride || !address_range(out, 4)) {
            reject(Fault::reserve);
            return;
        }

        tag_ = ctx.batch.tag;
        object_ = ctx.object;
        if (!same_bank(read)) {
            reject(Fault::bank);
            return;
        }
        if (!read_source(read, source_, true)) return;

        // RC3 clamps a count at capacity to capacity-1. Accept only a complete
        // list matching the published count of this read bank.
        if (!vertices || vertices % 3 || vertices != source_.vertices ||
            vertices >= source_.capacity || vertices > UINT16_MAX ||
            !address_range(source_.buffer, kStride * vertices)) {
            reject(Fault::geometry);
            return;
        }
        if (source_.texture >= 2048) {
            reject(Fault::texture);
            return;
        }

        first_ = ctx.batch.weather.used;
        draw_slot_ = ctx.batch.weather.count;
        if (!same_room(vertices)) {
            reject(Fault::capacity);
            return;
        }
        out_ = out;
        phase_ = Phase::reserving;
    }

    template <class Memory>
    void reserved(const Memory& read) {
        if (phase_ != Phase::reserving) {
            reject_order(OrderDetail::sequence);
            return;
        }
        if (!read.Word(out_, upload_) || !address_range(upload_, bytes()) ||
            !physical_range(read, upload_, bytes(), upload_physical_) ||
            overlaps(source_.buffer, bytes(), upload_, bytes())) {
            reject(Fault::reserve);
            return;
        }
        const auto source_physical = read.Physical(source_.buffer);
        std::uint32_t source_start;
        if (source_physical != UINT32_MAX &&
            (!physical_range(read, source_.buffer, bytes(), source_start) ||
             overlaps(source_start, bytes(), upload_physical_, bytes()))) {
            reject(Fault::reserve);
            return;
        }

        if (!read_pending(read, push_end_) ||
            !screen_history::ReadPushWindow(read, device_, cursor_, window_) ||
            push_end_ <= cursor_) {
            reject(Fault::reserve);
            return;
        }
        // 823A62B0 emits 14 DWORDs, or 25 with the bin and event packets.
        const auto command_bytes = push_end_ - cursor_;
        if ((command_bytes != 14 * 4 && command_bytes != 25 * 4) ||
            !physical_range(read, std::uint64_t{cursor_} + 4, command_bytes, command_physical_) ||
            overlaps(command_physical_, command_bytes, upload_physical_, bytes())) {
            reject_order(OrderDetail::reservation_span);
            return;
        }
        phase_ = Phase::reserved;
    }

    template <class Memory>
    void publish(const Memory& read, std::uint32_t device) {
        if (phase_ != Phase::reserved) {
            reject_order(OrderDetail::sequence);
            return;
        }
        if (device != device_ || ctx.device != device_) {
            reject(Fault::binding);
            return;
        }
        if (!same_source(read)) return;

        screen_history::PushWindow current{};
        std::uint32_t cursor, end;
        if (!read_pending(read, end) || end != push_end_ ||
            !screen_history::ReadPushWindow(read, device_, cursor, current) ||
            current != window_ || cursor != cursor_) {
            reject_order(OrderDetail::pending_window);
            return;
        }
        if (const auto detail = read_command(read); detail != OrderDetail::none) {
            reject_order(detail);
            return;
        }
        if (!same_room(source_.vertices)) {
            reject(Fault::capacity);
            return;
        }

        // 8220F530 still owns s0 and the raster state here. Its epilogue
        // restores those states before finish.
        if (!material(ctx, read, WeatherKind::rain, source_.texture, draw_)) {
            phase_ = Phase::failed;  // material has already rejected this draw.
            return;
        }
        draw_.kind = WeatherKind::rain;
        draw_.first = first_;
        draw_.count = source_.vertices;
        if (!read_vertices(read)) {
            reject(Fault::geometry);
            return;
        }
        phase_ = Phase::staged;
    }

    template <class Memory>
    void finish(const Memory& read) {
        if (phase_ == Phase::idle || phase_ == Phase::done || phase_ == Phase::failed) return;
        if (phase_ != Phase::staged) {
            if (phase_ == Phase::reserving) reject(Fault::reserve);
            else reject_order(OrderDetail::sequence);
            return;
        }
        if (!same_source(read)) return;

        screen_history::PushWindow after{};
        std::uint32_t cursor, physical;
        if (!screen_history::ReadPushWindow(read, device_, cursor, after) ||
            after.segment != window_.segment || cursor < push_end_ ||
            !physical_range(read, std::uint64_t{cursor_} + 4, cursor - cursor_, physical) ||
            physical != command_physical_) {
            reject_order(OrderDetail::commit_cursor);
            return;
        }
        if (const auto detail = read_command(read); detail != OrderDetail::none) {
            reject_order(detail, OrderDetail::commit_packet);
            return;
        }
        if (!same_room(source_.vertices)) {
            reject(Fault::capacity);
            return;
        }
        ctx.commit(draw_);
        phase_ = Phase::done;
    }

private:
    static constexpr std::uint32_t kStride = 20;
    static constexpr std::uint32_t kVtable = 0x8204F7EC;
    enum class Phase { idle, reserving, reserved, staged, done, failed };

    // Rain-only detail bits in the existing weather failure mask.
    enum class OrderDetail : std::uint32_t {
        none = 0,
        sequence = 1u << 20,
        reservation_span = 1u << 21,
        pending_window = 1u << 22,
        packet_read = 1u << 23,
        packet_setup = 1u << 24,
        packet_draw = 1u << 25,
        commit_cursor = 1u << 26,
        commit_packet = 1u << 27,
    };

    struct Source {
        std::uint32_t buffer{}, vertices{}, capacity{}, texture{};
        bool operator==(const Source&) const = default;
    };

    Phase phase_{Phase::idle};
    EmitterTag tag_{};
    Source source_{};
    WeatherDraw draw_{};
    screen_history::PushWindow window_{};
    std::uint32_t object_{}, device_{}, out_{}, upload_{}, upload_physical_{};
    std::uint32_t cursor_{}, push_end_{}, command_physical_{}, first_{}, draw_slot_{};

    void reject(Fault fault) {
        if (phase_ == Phase::failed || phase_ == Phase::done) return;
        phase_ = Phase::failed;
        ctx.reject(fault);
    }

    void reject_order(OrderDetail detail, OrderDetail stage = OrderDetail::none) {
        reject(static_cast<Fault>(static_cast<std::uint32_t>(Fault::order) |
                                  static_cast<std::uint32_t>(detail) |
                                  static_cast<std::uint32_t>(stage)));
    }

    std::uint32_t bytes() const { return kStride * source_.vertices; }

    static bool address_range(std::uint64_t base, std::uint32_t length) {
        return base && !(base & 3u) && length && base + length <= (std::uint64_t{1} << 32);
    }

    static bool overlaps(std::uint32_t a, std::uint32_t a_length,
                         std::uint32_t b, std::uint32_t b_length) {
        return a < std::uint64_t{b} + b_length && b < std::uint64_t{a} + a_length;
    }

    template <class Memory>
    static bool physical_range(const Memory& read, std::uint64_t address,
                               std::uint32_t length, std::uint32_t& physical) {
        if (!address_range(address, length)) return false;
        physical = read.Physical(address);
        const auto end = std::uint64_t{physical} + length;
        return end <= screen_history::kPhysicalLimit &&
               read.Physical(address + length - 1) == end - 1;
    }

    bool same_room(std::uint32_t count) const {
        const auto& weather = ctx.batch.weather;
        return weather.used == first_ && weather.count == draw_slot_ &&
               draw_slot_ < weather.draws.size() && first_ <= weather.vertices.size() &&
               count <= weather.vertices.size() - first_ && ctx.room(count);
    }

    template <class Memory>
    bool same_bank(const Memory& read) const {
        EmitterBank bank;
        return ctx.batch.tag == tag_ && tag_.update_ns &&
               emitter::ReadBank(read, tag_.bank.engine, bank) && bank == tag_.bank;
    }

    template <class Memory>
    bool read_source(const Memory& read, Source& source, bool check_alive) {
        // The factory allocates 100 bytes for this exact vtable. All fields
        // used here are within the same object and its selected R slot.
        std::uint32_t table;
        std::array<std::uint32_t, 25> words;
        if (ctx.object != object_ || !address_range(object_, 100) ||
            !read.Word(object_, table) || table != kVtable ||
            !read.Copy(object_, words.data(), words.size() * sizeof(words[0])) ||
            std::byteswap(words[0]) != kVtable) {
            reject(Fault::object);
            return false;
        }
        const auto word = [&words](unsigned offset) { return std::byteswap(words[offset / 4]); };
        const auto state = word(8);
        if (check_alive && ((state != 1 && state != 4) || word(12) != 2 || !word(88))) {
            reject(Fault::lifetime);
            return false;
        }
        // 8220E0E8 allocates 100 times the emission quota, at 20 B per vertex.
        const auto quota = word(60);
        if (!quota || quota > UINT32_MAX / (100 * kStride)) {
            reject(Fault::geometry);
            return false;
        }
        source = {word(92 + 4 * tag_.bank.index), word(40 + 4 * tag_.bank.index),
                  quota * 100, word(28)};
        return true;
    }

    template <class Memory>
    bool same_source(const Memory& read) {
        if (!same_bank(read)) {
            reject(Fault::bank);
            return false;
        }
        Source live;
        if (!read_source(read, live, false)) return false;
        if (live != source_) {
            reject(live.texture != source_.texture ? Fault::texture : Fault::lifetime);
            return false;
        }
        return true;
    }

    template <class Memory>
    bool read_pending(const Memory& read, std::uint32_t& end) const {
        const auto device = std::uint64_t{device_};
        std::uint32_t buffer, dwords;
        return read.Word(device + 13652, end) && end && !(end & 3) &&
               read.Word(device + 13656, buffer) && buffer == upload_ &&
               read.Word(device + 13664, dwords) && dwords == bytes() / 4;
    }

    template <class Memory>
    OrderDetail read_command(const Memory& read) const {
        // D+0 and D+13652 name the last DWORD, so the interval is (cursor_, push_end_].
        const auto length = push_end_ - cursor_;
        std::array<std::uint32_t, 25> words;
        if (!read.Copy(std::uint64_t{cursor_} + 4, words.data(), length))
            return OrderDetail::packet_read;
        const auto word = [&words](unsigned index) { return std::byteswap(words[index]); };
        // RC3 823A6370 builds the type-0 header from (5 << 16) | 18618.
        if (word(0) != 0x000548BAu || word(1) != 1 || word(2) || word(3) != 1 || word(4) ||
            word(5) != (upload_physical_ | 3u) || word(6) != (0x10000002u | bytes()) ||
            word(7) != 0x00025000u || word(8) || word(9) || word(10))
            return OrderDetail::packet_setup;

        const auto initiator = (source_.vertices << 16) | 0x84u;
        if (length == 14 * 4) {
            if (word(11) != 0xC0012201u || word(13) != initiator)
                return OrderDetail::packet_draw;
        } else if (word(11) != 0xC0015000u || word(12) != UINT32_MAX || word(13) ||
                   word(14) != 0xC0012201u || word(16) != initiator ||
                   word(17) != 0xC0015000u || word(18) != 0x80000000u || word(19) ||
                   word(20) != 0xC0015A01u || word(21) != 26 ||
                   word(23) != 0xC0004601u || word(24) != 25) {
            return OrderDetail::packet_draw;
        }
        return OrderDetail::none;
    }

    template <class Memory>
    bool read_vertices(const Memory& read) {
        constexpr std::uint32_t chunk_vertices = 32 * 3;
        constexpr std::uint32_t lanes = 5;
        constexpr std::array<std::uint32_t, 3> u{0x3F000000u, 0, 0x3F800000u};
        constexpr std::array<std::uint32_t, 3> v{0, 0x3F800000u, 0x3F800000u};
        std::array<std::uint32_t, chunk_vertices * lanes> original;
        std::array<std::uint32_t, chunk_vertices * lanes> uploaded;
        auto& destination = ctx.batch.weather.vertices;
        for (std::uint32_t first = 0; first < source_.vertices; first += chunk_vertices) {
            const auto count = std::min(chunk_vertices, source_.vertices - first);
            const auto offset = first * kStride;
            if (!read.Copy(std::uint64_t{source_.buffer} + offset, original.data(), count * kStride) ||
                !read.Copy(std::uint64_t{upload_} + offset, uploaded.data(), count * kStride) ||
                !std::equal(original.begin(), original.begin() + count * lanes, uploaded.begin()))
                return false;
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto* raw = uploaded.data() + i * lanes;
                const auto x = std::byteswap(raw[0]);
                const auto y = std::byteswap(raw[1]);
                const auto z = std::byteswap(raw[2]);
                const auto corner = i % 3;
                constexpr std::uint32_t exponent = 0x7F800000u;
                if ((x & exponent) == exponent || (y & exponent) == exponent ||
                    (z & exponent) == exponent ||
                    std::byteswap(raw[3]) != u[corner] || std::byteswap(raw[4]) != v[corner])
                    return false;
                destination[first_ + first + i] = {
                    std::bit_cast<float>(x), std::bit_cast<float>(y), std::bit_cast<float>(z),
                    std::bit_cast<float>(u[corner]), std::bit_cast<float>(v[corner])};
            }
        }
        return true;
    }
};

}  // namespace n3::mission::weather::rain

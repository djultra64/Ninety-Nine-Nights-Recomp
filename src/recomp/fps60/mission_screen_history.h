#pragma once

// Draw-thread provenance for the guest's intent to sample the previous world resolve.
// Authored by djultra64.
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace n3::mission::screen_history {

enum class Fault : std::uint32_t {
    none = 0,
    no_writer = 1u << 0,
    // Conservative vetoes for a potentially destructive copy.
    possible_ui_write = 1u << 1,
    possible_overlap = 1u << 2,
    unknown_writer = 1u << 3,
    lifetime = 1u << 4,
    owner = 1u << 5,
    sequence = 1u << 6,
    destination = 1u << 7,
    copy_state = 1u << 8,
    submission = 1u << 9,
    binding = 1u << 10,
    dimensions = 1u << 11,
    format = 1u << 12,
    sampler = 1u << 13,
    owner_scope = 1u << 14,
    owner_pass = 1u << 15,
    owner_device = 1u << 16,
    owner_camera = 1u << 17,
    owner_target = 1u << 18,
    owner_sweep = 1u << 19,
    destination_args = 1u << 20,
    destination_object = 1u << 21,
    destination_fetch = 1u << 22,
    destination_extent = 1u << 23,
    copy_read = 1u << 24,
    copy_route = 1u << 25,
    copy_base = 1u << 26,
    copy_extent = 1u << 27,
    submission_callback = 1u << 28,
    submission_bin = 1u << 29,
    submission_cursor = 1u << 30,
    submission_draw = 1u << 31,
};

constexpr std::uint32_t FaultBit(Fault fault) { return static_cast<std::uint32_t>(fault); }

// Copyable with EmitterDiagnostics. Contains no guest address or resource ID.
struct Diagnostics {
    std::uint32_t faults{}, world_candidates{}, world_submitted{}, samples{};
    std::uint16_t width{}, height{}, pitch{}, swizzle{};
    std::uint8_t format{}, endian{}, dimension{}, component_flags{};
    std::uint8_t clamp_u{}, clamp_v{}, min_filter{}, mag_filter{}, mip_filter{}, anisotropy{};
    std::uint8_t lod_min{}, lod_max{}, packed_mips{}, copy_format{};
    std::uint32_t foreign_site{}, foreign_step{};

    void reject(Fault fault) { faults |= FaultBit(fault); }
    void reject(Fault stage, Fault reason) { faults |= FaultBit(stage) | FaultBit(reason); }

    void sample(std::uint32_t w0, std::uint32_t w1, std::uint32_t w2, std::uint32_t w3,
                std::uint32_t w4, std::uint32_t w5) {
        // Keep the first effective s1 in this bank. Faults accumulate across the bank.
        if (samples++) return;
        dimension = (w5 >> 9) & 3;
        width = (w2 & 0x1FFFu) + 1;
        height = ((w2 >> 13) & 0x1FFFu) + 1;
        pitch = ((w0 >> 22) & 0x1FFu) * 32;
        format = w1 & 63;
        endian = (w1 >> 6) & 3;
        swizzle = (w3 >> 1) & 0xFFF;
        component_flags = ((w0 >> 2) & 0xFFu) != 0 ? 1 : 0;
        component_flags |= (w3 & 1u) ? 2 : 0;
        component_flags |= (w3 & (63u << 13)) ? 4 : 0;
        component_flags |= (w1 & (1u << 10)) ? 8 : 0;
        clamp_u = (w0 >> 10) & 7;
        clamp_v = (w0 >> 13) & 7;
        mag_filter = (w3 >> 19) & 3;
        min_filter = (w3 >> 21) & 3;
        mip_filter = (w3 >> 23) & 3;
        anisotropy = (w3 >> 25) & 7;
        lod_min = (w4 >> 2) & 15;
        lod_max = (w4 >> 6) & 15;
        packed_mips = (w5 >> 11) & 1;
    }
};

inline constexpr std::uint32_t kPhysicalLimit = 0x20000000, kPhysicalPageMask = 0x1FFFF000;
inline constexpr std::uint32_t kWorldResolve = 0x8224B6E0, kUiResolve = 0x822AB18C;
inline constexpr std::uint32_t kCopyCaller = 0x823A157C;
inline constexpr std::uint32_t kHistoryFormat = 6, kHistorySwizzle = 0xA0A;
inline std::atomic<std::uint64_t> lifetime{1};
inline std::atomic<std::uint32_t> external_writers{0};

inline std::uint64_t CurrentLifetime() {
    const auto before = lifetime.load(std::memory_order_acquire);
    if (external_writers.load(std::memory_order_acquire)) return 0;
    return lifetime.load(std::memory_order_acquire) == before ? before : 0;
}

struct Span {
    std::uint32_t begin{}, end{};

    explicit operator bool() const { return begin && begin < end; }
    bool overlaps(Span other) const { return begin < other.end && other.begin < end; }
    bool operator==(const Span&) const = default;
};

template <class Memory>
Span TiledSpan(const Memory& read, std::uint32_t base, std::uint32_t width, std::uint32_t height,
               std::uint32_t pitch, std::uint32_t format) {
    if (!base || (base & 4095) || base >= kPhysicalLimit ||
        !width || width > pitch || pitch > 8192 || !height || height > 8192) return {};
    const auto length = read.ResolveExtent(width, height, pitch, format);
    if (!length || length > kPhysicalLimit - base) return {};
    return {base, base + length};
}

struct Texture {
    Span span{};
    std::uint32_t object{}, row_layout{}, width{}, height{}, pitch{}, format{};
    bool operator==(const Texture&) const = default;
};

inline bool HasSeparateLevelZero(std::uint32_t mip_levels, std::uint32_t mip_layout,
                                 std::uint32_t width, std::uint32_t height) {
    // RC3 enables packed mips when creating Q+124 even with one level.
    // The packed tail starts after level zero when both dimensions exceed 16.
    return !(mip_levels & 0x3FCu) && (!(mip_layout & 0x800u) || (width > 16 && height > 16));
}

// Base-level 2D interval for ordinary full resolves, in Xenos physical space.
// Read only the object header. The address space maps the E alias with its page bias.
template <class Memory>
Texture ReadTexture(const Memory& read, std::uint32_t object) {
    std::uint32_t w0, w1, w2, w4, w5;
    const auto address = std::uint64_t{object};
    if (!object || !read.Word(address + 16, w0) || !read.Word(address + 20, w1) ||
        !read.Word(address + 24, w2) || !read.Word(address + 32, w4) ||
        !read.Word(address + 36, w5) || (w0 & 3) != 2 || !(w0 >> 31) ||
        (w1 & 0x400u) || (w2 >> 26) || (w5 & 0x600u) != 0x200u) return {};
    const auto format = w1 & 63u;
    const auto width = (w2 & 0x1FFFu) + 1;
    const auto height = ((w2 >> 13) & 0x1FFFu) + 1;
    if (!HasSeparateLevelZero(w4, w5, width, height)) return {};
    const auto pitch = ((w0 >> 22) & 0x1FFu) * 32;
    const auto base = read.Physical(w1 & 0xFFFFF000u);
    const auto span = TiledSpan(read, base, width, height, pitch, format);
    if (!span) return {};
    return {span, object, w0 & 0xFFC00000u, width, height, pitch, format};
}

template <class Memory>
bool HistoryObject(const Memory& read, std::uint32_t engine, std::uint32_t& effects,
                   std::uint32_t& id, std::uint32_t& texture) {
    std::uint32_t entry;
    return read.Word(std::uint64_t{engine} + 304, effects) && effects &&
           read.Word(std::uint64_t{effects} + 124, id) && id < 2048 &&
           read.Word(std::uint64_t{engine} + 4 * (8942 + id), entry) && entry &&
           read.Word(std::uint64_t{entry} + 12, texture) && texture;
}

struct Copy {
    std::uint32_t control{}, base{}, pitch{}, height{}, info{};
    std::uint32_t format() const { return (info >> 7) & 63; }
};

template <class Memory>
bool ReadCopy(const Memory& read, std::uint32_t device, Copy& out) {
    std::uint32_t pitch;
    const auto address = std::uint64_t{device};
    if (!read.Word(address + 11864, out.control) || !read.Word(address + 11868, out.base) ||
        !read.Word(address + 11872, pitch) || !read.Word(address + 11876, out.info)) return false;
    out.pitch = pitch & 0x3FFFu;
    out.height = (pitch >> 16) & 0x3FFFu;
    return true;
}

inline void CheckWorldCopy(const Copy& copy, const Texture& dest, Diagnostics& diagnostics) {
    // Raw/convert from RT0 to 2D storage compatible with 8_8_8_8.
    if ((copy.control & 7u) || ((copy.control >> 20) & 3u) >= 2 || (copy.info & 0x78u) ||
        (copy.format() != kHistoryFormat && copy.format() != 14 && copy.format() != 50))
        diagnostics.reject(Fault::copy_state, Fault::copy_route);
    if (dest.span && copy.base != dest.span.begin)
        diagnostics.reject(Fault::copy_state, Fault::copy_base);
    if (dest.span && (copy.pitch != dest.pitch || copy.height != dest.height))
        diagnostics.reject(Fault::copy_state, Fault::copy_extent);
}

// The existing detail bits also qualify unknown_writer. The stage and
// world_submitted distinguish an inherited writer veto from world validation.
struct ForeignResolve {
    Span span{};
    Fault fault{Fault::destination_fetch};
    std::uint32_t step{}; // Position in the foreign-copy checks. Diagnostic only.
};

template <class Memory, std::size_t Size>
bool ReadResolveWords(const Memory& read, std::uint64_t address,
                      std::array<std::uint32_t, Size>& words) {
    if ((address & 3u) || !read.Copy(address, words.data(), Size * sizeof(std::uint32_t)))
        return false;
    for (auto& word : words) word = std::byteswap(word);
    return true;
}

template <class Memory>
ForeignResolve ForeignWriteSpan(const Memory& read, std::uint32_t device, const Copy& copy,
                                std::uint32_t object, std::uint32_t rect_address,
                                std::uint32_t point_address, bool base_subresource,
                                bool tiled_pass) {
    if (!base_subresource) return {{}, Fault::destination_args};
    const auto dev = std::uint64_t{device};
    std::uint8_t flags;
    if (!read.Byte(dev + 10432, flags)) return {{}, Fault::copy_read};
    if (tiled_pass != bool(flags & 0x10u)) return {{}, Fault::copy_extent, 1};
    std::array<std::uint32_t, 6> fetch{};
    if (!object || !ReadResolveWords(read, std::uint64_t{object} + 16, fetch) ||
        (fetch[0] & 3u) != 2 || !(fetch[0] >> 31) ||
        (fetch[1] & 0x400u) || (fetch[5] & 0x600u) != 0x200u)
        return {};

    // 823A0D60 uses the size and border bit of level zero, independently of LOD.
    const auto border_size = 1u + ((fetch[3] >> 30) & 2u);
    const auto width = (fetch[2] & 0x1FFFu) + border_size;
    const auto height = ((fetch[2] >> 13) & 0x1FFFu) + border_size;
    const auto pitch = ((fetch[0] >> 22) & 0x1FFu) * 32;
    const auto base = read.Physical(fetch[1] & 0xFFFFF000u);
    if (!base || (base & 4095u) || base >= kPhysicalLimit ||
        !pitch || pitch > 8192 || width > pitch || height > 8192 ||
        ((fetch[5] & 0x800u) && (width <= 16 || height <= 16)))
        return {};

    std::array<std::uint32_t, 4> rect{0, 0, width, height};
    std::array<std::uint32_t, 2> point{};
    if ((rect_address && !ReadResolveWords(read, rect_address, rect)) ||
        (point_address && !ReadResolveWords(read, point_address, point)) ||
        // Matching source and destination origins cancels RC3's base adjustment.
        rect[0] != point[0] || rect[1] != point[1] ||
        rect[0] >= rect[2] || rect[1] >= rect[3] || rect[2] > width || rect[3] > height)
        return {{}, Fault::destination_args};

    const auto source = copy.control & 7u;
    if (source > 4 || ((copy.control >> 20) & 3u) >= 2 || (copy.info & 0x78u) ||
        copy.base != base || copy.pitch != pitch || copy.height != height - point[1])
        return {{}, Fault::copy_extent, 2};

    // Rex uses a 32-bit D24S8 layout for either depth variant, regardless of
    // COPY_DEST_INFO. In color mode the hardware copy format sets the stride.
    const auto format = source == 4 ? 22u : copy.format();
    // The ordinary RC3 scissor sets a zero window origin. Tile scissor
    // origins below can only move the pre-aligned vertices toward zero.
    const auto right = (rect[2] + 7u) & ~7u;
    const auto bottom = (rect[3] + 7u) & ~7u;
    auto span = TiledSpan(read, base, right, bottom, pitch, format);
    if (!span) return {{}, Fault::copy_extent, 3};

    if (!tiled_pass) return {span, Fault::none};

    // 8239C928 also emits a per-bin window origin of (-x,-y). RC3 can
    // replace RB_COPY_DEST_BASE by base + (tile.y*pitch + tile.x*32)*stride
    // before 823A0C50, and the CPU shadow still holds the unshifted base.
    // Bound every candidate with the same unshifted upper rectangle, even
    // if a replay uses a different bin mask for its scissor and copy.
    constexpr std::uint32_t max_bins = 15;  // Two adjacent 240-byte RC3 tables.
    std::uint32_t mask, bins;
    if (!read.Word(dev + 12960, mask) || !read.Word(dev + 12996, bins))
        return {{}, Fault::copy_read};
    if (!rect_address || !point_address || !bins || bins > max_bins)
        return {{}, Fault::copy_extent, 4};
    const auto fetch_format = fetch[1] & 63u;
    std::uint32_t layout;
    if (!read.Word(0x820008D8u + (fetch_format & ~1u) * 2u, layout))
        return {{}, Fault::copy_read};
    const auto native_stride = (layout >> ((fetch_format & 1u) ? 3 : 19)) & 31u;
    if (native_stride != 4 || read.ResolveExtent(32, 32, 32, format) != 4096)
        return {{}, Fault::copy_extent, 5};

    const auto length = span.end - span.begin;
    bool selected = false;
    for (std::uint32_t bin = 0; bin < bins; ++bin) {
        const auto offset = std::uint64_t{bin} * 16;
        std::array<std::uint32_t, 4> region{};
        std::array<std::uint32_t, 2> origin{};
        if (!ReadResolveWords(read, dev + 13000 + offset, region) ||
            !ReadResolveWords(read, dev + 13240 + offset, origin))
            return {{}, Fault::copy_read};
        if (region[0] >= region[2] || region[1] >= region[3] ||
            region[2] > width || region[3] > height ||
            origin[0] != (region[0] & ~31u) || origin[1] != (region[1] & ~31u))
            return {{}, Fault::copy_extent, 6};
        if (mask == (3u << (2 * bin))) {
            // 823A9E90 copies the selected bin's rectangle; it may round
            // the high edges to eight before passing it to 823A0D60.
            selected = point[0] == region[0] && point[1] == region[1] &&
                (rect[2] == region[2] || rect[2] == ((region[2] + 7u) & ~7u)) &&
                (rect[3] == region[3] || rect[3] == ((region[3] + 7u) & ~7u));
        }
        const auto rebased = std::uint64_t{base} +
            (std::uint64_t{origin[1]} * pitch + std::uint64_t{origin[0]} * 32u) * native_stride;
        if ((rebased & 4095u) || rebased + length > kPhysicalLimit)
            return {{}, Fault::copy_extent, 7};
        const auto end = static_cast<std::uint32_t>(rebased + length);
        if (end > span.end) span.end = end;
    }
    if (!selected) return {{}, Fault::copy_extent, 8};
    return {span, Fault::none};
}

struct PushWindow {
    std::uint32_t segment{}, reserve{};
    bool operator==(const PushWindow&) const = default;
};

template <class Memory>
bool ReadPushWindow(const Memory& read, std::uint32_t device, std::uint32_t& cursor, PushWindow& window) {
    const auto address = std::uint64_t{device};
    return read.Word(address, cursor) && read.Word(address + 8, window.reserve) &&
           read.Word(address + 14028, window.segment) &&
           // An empty segment starts one dword after its last-written cursor.
           window.segment && window.reserve && window.segment <= std::uint64_t{cursor} + 4 && !(cursor & 3u);
}

template <class Memory>
bool EncodedBinSetup(const Memory& read, std::uint32_t cursor, std::uint32_t end) {
    constexpr std::uint32_t bytes = 13 * 4;
    std::uint32_t header, zero;
    return cursor && cursor <= UINT32_MAX - bytes && end == cursor + bytes &&
           read.Word(std::uint64_t{cursor} + 11 * 4, header) && header == 0xC0015000u &&
           read.Word(end, zero) && !zero;
}

template <class Memory>
bool Contiguous(const Memory& read, std::uint32_t first, std::uint32_t last) {
    const auto physical = read.Physical(first);
    return last >= first && last - first <= 4096 && physical < kPhysicalLimit &&
           physical + (last - first) < kPhysicalLimit && read.Physical(last) == physical + (last - first);
}

// Parse the inline PM4 after one dword through another and identify RC3's two
// setup packets and the only resolve draw.
template <class Memory>
Fault SingleDraw(const Memory& read, std::uint32_t before, std::uint32_t cursor) {
    std::uint32_t earlier{}, previous{};
    bool drew = false;
    for (auto position = std::uint64_t{before} + 4; position <= cursor;) {
        std::uint32_t header;
        if (!read.Word(position, header)) return Fault::submission_draw;
        const auto type = header >> 30;
        std::uint32_t payload = 0;  // Type 2 and the SDK's zero header are one dword.
        if (header && (type == 0 || type == 3)) payload = ((header >> 16) & 0x3FFFu) + 1;
        if (type == 1) payload = 2;
        const auto packet_end = position + 4ull * payload;
        if (packet_end > cursor) return Fault::submission_draw;
        if (!drew && type == 3) {
            const auto opcode = (header >> 8) & 0x7Fu;
            if (opcode == 0x37 || opcode == 0x3F || opcode == 0x44) return Fault::submission_draw;
        }
        if (header == 0xC0003601u) {  // Predicated DRAW_INDX_2, one payload.
            std::uint32_t initiator;
            if (drew || earlier != 0x00054800u || previous != 0x00025000u ||
                !read.Word(position + 4, initiator) || initiator != 0x00030088u) return Fault::submission_draw;
            drew = true;
        }
        earlier = previous;
        previous = header;
        position = packet_end + 4;
    }
    return drew ? Fault::none : Fault::submission_draw;
}

// The thirteen dwords that 823A0D60 writes at once, at 823A1700. Only the one
// register write of 823A15E4 may come before them.
template <class Memory>
bool ClosedDraw(const Memory& read, std::uint32_t bin_end, std::uint32_t next_segment) {
    constexpr std::uint32_t block = 13 * 4;
    std::uint32_t header;
    if (bin_end > UINT32_MAX - 8 - block || !read.Word(std::uint64_t{bin_end} + 4, header)) return false;
    auto start = bin_end;
    if (header != 0x00054800u) {
        if (header < 0x2001u || header > 0x2005u || header == 0x2002u) return false;
        start += 8;
    }
    const auto end = start + block;
    // A segment that opens inside the block means that these dwords are stale.
    return !(next_segment > bin_end && next_segment <= end) && Contiguous(read, bin_end, end) &&
           SingleDraw(read, start, end) == Fault::none;
}

template <class Memory>
Fault CommittedDraw(const Memory& read, std::uint32_t device, std::uint32_t bin_end,
                    const PushWindow& before) {
    std::uint32_t cursor;
    PushWindow after;
    if (!bin_end || bin_end < before.segment || !ReadPushWindow(read, device, cursor, after))
        return Fault::submission_cursor;
    // D+0 names the last written dword. 823A8528 may lower the reserve alone.
    if (after.segment == before.segment) {
        if (cursor <= bin_end || !Contiguous(read, bin_end, cursor)) return Fault::submission_cursor;
        return SingleDraw(read, bin_end, cursor);
    }
    // A full segment is closed by 823A91D8 between the packets, after the draw
    // at 823A17A0 or before it at 823A15DC and 823A1634.
    if (ClosedDraw(read, bin_end, after.segment)) return Fault::none;
    const auto first = after.segment - 4;
    if (cursor <= first || !Contiguous(read, first, cursor)) return Fault::submission_cursor;
    return SingleDraw(read, first, cursor);
}
}  // namespace n3::mission::screen_history

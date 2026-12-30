#pragma once

// Draw-thread snapshot of billboards from the main world pass. The transport is owned by Stream.
// Authored by djultra64.
#include "mission_billboard.h"
#include "mission_particles.h"
#include "mission_player.h"
#include "mission_sample.h"
#include "mission_screen_history.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <span>

namespace n3::mission {

namespace emitter {

inline constexpr std::uint32_t kReadBank = 0x82B4774C;
inline constexpr std::uint32_t kVertexConstants = 1920;
inline constexpr std::uint32_t kParticlePassCaller = 0x8224BC48;
inline constexpr std::uint32_t kEmitterCaller = 0x82251AAC;
inline constexpr std::uint32_t kChildCaller = 0x822A9354;
inline constexpr std::uint32_t kParticleIndexedCaller = 0x822A75B0;
inline constexpr std::uint32_t kParticleTailCaller = 0x822A7600;
inline constexpr std::uint32_t kParticleHeadCaller = 0x822A7684;
inline constexpr std::uint32_t kDeviceIndexedCaller = 0x82278E4C;
inline constexpr std::uint32_t kParticleImmediateTailCaller = 0x822A7638;
inline constexpr std::uint32_t kParticleImmediateBaseCaller = 0x822A76B4;
inline constexpr std::uint32_t kDeviceImmediateCaller = 0x82278ED4;
inline constexpr std::uint32_t kImmediateBeginCaller = 0x823A69A8;
inline constexpr std::uint32_t kImmediateStride = 44;

inline bool ParticleImmediateSite(std::uint32_t site) {
    return site == kParticleImmediateTailCaller || site == kParticleImmediateBaseCaller;
}

inline bool ParticleIndexedSite(std::uint32_t site) {
    return site == kParticleIndexedCaller || site == kParticleTailCaller || site == kParticleHeadCaller;
}

using Float4 = billboard::Float4;
using Position = billboard::Float3;

// Draw-thread attestation from the last writer of the history allocation.
// The producer invalidates this before an unproven write or continuity break.
struct ScreenHistory {
    EmitterTag consumer{};
    std::uint32_t device{}, camera{}, color_target{};
    std::uint32_t effects{}, texture_id{};
    screen_history::Texture texture{};
    std::uint64_t lifetime{};
};

struct Pass {
    EmitterBatch& batch;
    const ParticleCatalog& catalog;
    std::uint32_t camera{}, width{}, height{}, context{}, device{}, color_target{}, depth_target{};
    // Each map may register the same family under a different ordinal.
    // This cache is local to one traversal of the live descriptor table.
    std::array<std::uint32_t, 2048> descriptors{};
    std::array<std::uint16_t, 2048> families{};  // Zero until matched, then index + 1.
    std::size_t descriptor_count{};
    std::bitset<65536> seen_slots;
    // Borrowed from the draw thread for this traversal. No evidence by default.
    const ScreenHistory* screen_history{};
};

struct Source {
    Pass& pass;
    std::uint32_t emitter{}, slot{}, id{}, age{}, descriptor{};
    const ParticleFamily* family{};
    bool cpu{}, cycle{}, camera_fade{};
    std::bitset<kParticleChildren> children;
};

struct Draw {
    Source& source;
    std::uint32_t effect{}, child{}, ordinal{}, slot{}, index_count{}, first_index{};
    bool indexed{}, observed_callback{};
    std::uint32_t site{kParticleIndexedCaller}, tail_first{};
    std::uint8_t observed_sites{};
    bool immediate{};
    std::uint32_t cpu_ib{}, cpu_vb{}, cpu_vertices{};
    bool history{};
};

template <class Memory>
bool ReadBank(const Memory& read, std::uint32_t engine, EmitterBank& bank) {
    bank = {engine, 0, 0};
    return engine && read.Word(kReadBank, bank.index) && bank.index < 2 &&
           read.Word(std::uint64_t{engine} + 20392 + 4 * bank.index, bank.serial);
}

template <class Memory>
bool ReadVectorSlot(const Memory& read, std::uint64_t vector, std::uint32_t slot,
                    std::uint32_t& value, std::uint32_t limit = 65536) {
    std::uint32_t first, end, capacity;
    return read.Word(vector + 4, first) && read.Word(vector + 8, end) &&
           read.Word(vector + 12, capacity) && first && !(first & 3) &&
           end >= first && capacity >= end && !((end | capacity) & 3) &&
           (capacity - first) / 4 <= limit && slot < (end - first) / 4 &&
           read.Word(std::uint64_t{first} + 4 * slot, value);
}

template <std::size_t N, class Memory>
bool ReadFloats(const Memory& read, std::uint64_t address, std::array<float, N>& values) {
    std::array<std::uint32_t, N> words;
    if (!address || (address & 3) || !read.Copy(address, words.data(), sizeof(words))) return false;
    for (std::size_t i = 0; i < N; ++i) {
        const auto word = std::byteswap(words[i]);
        if ((word & 0x7F800000u) == 0x7F800000u) return false;
        values[i] = std::bit_cast<float>(word);
    }
    return true;
}

inline bool Near(float a, float b) {
    return std::abs(a - b) <= 0.0001f * std::max({1.f, std::abs(a), std::abs(b)});
}

template <std::size_t N>
bool Near(const std::array<float, N>& a, const std::array<float, N>& b) {
    for (std::size_t i = 0; i < N; ++i) {
        if (!Near(a[i], b[i])) return false;
    }
    return true;
}

template <class Memory>
bool OpenPass(const Memory& read, Pass& pass) {
    const auto& tag = pass.batch.tag;
    const auto engine = std::uint64_t{tag.bank.engine};
    const auto id = static_cast<std::uint32_t>(tag.camera);
    std::uint32_t owner, owner_id, active_camera, type, mode, camera_target;
    detail::Objects objects{};
    if (!read.Word(detail::kPlayerCamera, owner) || !owner || owner != (tag.camera >> 32) ||
        !read.Word(std::uint64_t{owner} + 16, owner_id) || owner_id != id ||
        !read.Word(engine + 66268, objects.count) || objects.count > detail::kVectorWords ||
        !read.Word(engine + 66272, objects.table) || !objects.table ||
        !detail::Resolve(read, objects, id, pass.camera) ||
        !read.Word(engine + 20424, active_camera) || active_camera != pass.camera ||
        !read.Word(std::uint64_t{pass.camera} + 12, type) || type != detail::kCameraObject ||
        !read.Word(std::uint64_t{pass.camera} + 216, mode) || mode ||
        !read.Word(std::uint64_t{pass.camera} + 224, camera_target) || !(camera_target & 0x80000000u) ||
        !read.Word(std::uint64_t{pass.camera} + 256, pass.width) || !pass.width ||
        !read.Word(std::uint64_t{pass.camera} + 260, pass.height) || !pass.height) {
        pass.batch.status = EmitterStatus::camera;
        return false;
    }
    if (!read.Word(engine + 22156, pass.context) || !pass.context ||
        !read.Word(std::uint64_t{pass.context} + 16, pass.device) || !pass.device ||
        !read.Word(std::uint64_t{pass.device} + 12536, pass.color_target) || !pass.color_target ||
        !read.Word(std::uint64_t{pass.device} + 12552, pass.depth_target) || !pass.depth_target) {
        pass.batch.status = EmitterStatus::target;
        return false;
    }

    pass.batch.status = EmitterStatus::complete;
    return true;
}

template <class Memory>
bool SameIdentity(const Memory& read, const Source& source) {
    const auto engine = std::uint64_t{source.pass.batch.tag.bank.engine};
    const auto address = std::uint64_t{source.emitter};
    std::uint32_t id, entry, descriptor;
    std::uint8_t active;
    return source.id && source.id != UINT32_MAX && (source.id & 0xFFFFu) == source.slot &&
           ReadVectorSlot(read, engine + 63788, source.slot, id) && id == source.id &&
           ReadVectorSlot(read, engine + 63772, source.slot, entry) && entry == source.emitter &&
           read.Byte(address + 17, active) && active &&
           read.Word(address + 28, descriptor) && descriptor == source.descriptor;
}

template <class Memory>
bool ReadCatalog(const Memory& read, Pass& pass) {
    const auto vector = std::uint64_t{pass.batch.tag.bank.engine} + 63820;
    std::uint32_t first, end;
    if (!read.Word(vector + 4, first) || !first || !read.Word(vector + 8, end) ||
        end < first || ((first | end) & 3)) return false;
    auto& entries = pass.descriptors;
    const auto count = (end - first) / 4;
    if (!count || count > entries.size() ||
        !read.Copy(first, entries.data(), count * sizeof(entries[0]))) return false;
    for (std::size_t i = 0; i < count; ++i) entries[i] = std::byteswap(entries[i]);
    pass.descriptor_count = count;
    return true;
}

template <class Memory>
const ParticleFamily* ResolveFamily(const Memory& read, Source& source) {
    auto& pass = source.pass;
    const auto entries = std::span(pass.descriptors).first(pass.descriptor_count);
    const auto found = std::ranges::find(entries, source.descriptor);
    if (found == entries.end()) return nullptr;
    auto& resolved = pass.families[found - entries.begin()];
    const auto& families = pass.catalog.families;
    if (!resolved) {
        std::uint32_t capacity, ptr = 0;
        const auto descriptor = std::uint64_t{source.descriptor};
        if (!read.Word(descriptor + 72, capacity)) return nullptr;
        if (capacity >= 16) {
            if (!read.Word(descriptor + 52, ptr)) return nullptr;
        } else {
            if (descriptor + 52 > UINT32_MAX) return nullptr;
            ptr = static_cast<std::uint32_t>(descriptor + 52);
        }
        Name name{};
        if (!detail::ReadAssetName(read, ptr, name)) return nullptr;
        const auto family = std::ranges::lower_bound(families, name, {}, &ParticleFamily::name);
        if (family == families.end() || family->name != name) return nullptr;
        // A reordered or truncated family must never borrow another child's material.
        std::uint32_t first, end;
        if (!read.Word(descriptor + 20, first) || !first || !read.Word(descriptor + 24, end) ||
            end < first || end - first != family->slots.size() * 4) {
            pass.batch.diagnostics.reject(Reject::descriptor_count);
            return nullptr;
        }
        resolved = static_cast<std::uint16_t>(family - families.begin() + 1);
    }
    return &families[resolved - 1];
}

template <class Memory>
bool OpenSource(const Memory& read, Source& source, std::uint32_t context, std::uint32_t slot_bytes) {
    auto& pass = source.pass;
    auto& diagnostics = pass.batch.diagnostics;
    ++diagnostics.calls;
    const auto address = std::uint64_t{source.emitter};
    const auto engine = std::uint64_t{pass.batch.tag.bank.engine};
    if (!address || context != pass.context || (slot_bytes & 3) ||
        !read.Word(address + 28, source.descriptor) || !source.descriptor) return diagnostics.reject(Reject::source);
    if (!pass.descriptor_count && !ReadCatalog(read, pass)) {
        pass.batch.status = EmitterStatus::descriptor;
        return false;
    }
    source.family = ResolveFamily(read, source);
    if (!source.family) return diagnostics.reject(Reject::unknown);
    ++diagnostics.family;
    source.slot = slot_bytes / 4;
    if (!ReadVectorSlot(read, engine + 63788, source.slot, source.id) || !SameIdentity(read, source)) {
        ++diagnostics.identity;
        return diagnostics.reject(Reject::identity);
    }
    std::uint8_t cpu, cycle, adjustment, drawable;
    if (!read.Word(address + 8, source.age) || !read.Byte(address + 18, drawable) ||
        !read.Byte(address + 21, cpu) || !read.Byte(address + 22, cycle) ||
        !read.Byte(address + 23, adjustment)) {
        ++diagnostics.parameters;
        return false;
    }
    if (source.age < 32) diagnostics.entered_ages |= 1u << source.age;
    if (!drawable) return diagnostics.reject(Reject::drawable);
    source.cycle = cycle != 0;
    source.camera_fade = adjustment != 0;
    ++diagnostics.source_modes[(source.cycle ? 1u : 0u) | (source.camera_fade ? 2u : 0u)];
    if (pass.seen_slots.test(source.slot)) {
        ++diagnostics.duplicates;
        return false;
    }
    pass.seen_slots.set(source.slot);
    source.cpu = cpu != 0;
    return true;
}

template <class Memory>
bool OpenDraw(const Memory& read, Draw& draw, std::uint8_t immediate) {
    auto& source = draw.source;
    auto& diagnostics = source.pass.batch.diagnostics;
    const auto& slots = source.family->slots;
    if (draw.ordinal >= slots.size() || draw.ordinal >= kParticleChildren)
        return diagnostics.reject(Reject::child_slot);
    draw.history = (source.family->history_mask & (std::uint64_t{1} << draw.ordinal)) != 0;
    const bool has_texture = slots[draw.ordinal] < source.pass.catalog.textures.size();
    if (!draw.history && !has_texture) return diagnostics.reject(Reject::child_slot);
    std::uint32_t child;
    if (!draw.child || !ReadVectorSlot(read, std::uint64_t{source.descriptor} + 16, draw.ordinal, child, 64) ||
        child != draw.child) {
        ++diagnostics.identity;
        return diagnostics.reject(Reject::child);
    }
    std::uint32_t selector = 1;
    if (source.cpu && !read.Word(std::uint64_t{child} + 100, selector))
        return diagnostics.reject(Reject::selector_read);
    if (immediate != (source.cpu && selector == 0))
        return diagnostics.reject(Reject::selector_mismatch);
    draw.immediate = immediate != 0;
    if (source.children.test(draw.ordinal)) {
        ++diagnostics.duplicates;
        return false;
    }
    source.children.set(draw.ordinal);
    if (draw.history) {
        ++diagnostics.history_requested;
        std::uint32_t live_history;
        if (!read.Word(std::uint64_t{child} + 104, live_history) || !live_history ||
            (draw.immediate && live_history != 1)) {
            ++diagnostics.history_unsupported;
            return diagnostics.reject(Reject::history);
        }
        if (!has_texture) {
            ++diagnostics.history_unsupported;
            return diagnostics.reject(Reject::child_slot);
        }
    }
    draw.slot = std::uint32_t(slots[draw.ordinal]);
    ++diagnostics.child;
    return true;
}

template <class Memory>
bool ReadRaster(const Memory& read, std::uint64_t device, EmitterRaster& raster) {
    // The guest flush emits the two ranges at 0x2100 and 0x2200 and fetch slot 0.
    if (!read.Word(device + 11636, raster.depth) || !read.Word(device + 11640, raster.blend) ||
        !read.Word(device + 11644, raster.color_control) || !read.Word(device + 11548, raster.color_mask) ||
        !read.Word(device + 11588, raster.alpha_ref) || !read.Word(device + 11656, raster.polygon) ||
        !read.Word(device + 11668, raster.mode) || !read.Word(device + 11760, raster.query)) return false;
    std::array<std::uint32_t, 6> words;
    if (!read.Copy(device + 1152, words.data(), sizeof(words))) return false;
    for (std::size_t i = 0; i < words.size(); ++i) raster.texture_fetch[i] = std::byteswap(words[i]);
    raster.texture_fetch[1] &= 0xFFF;  // Drop base address.
    raster.texture_fetch[5] &= 0xFFF;  // Drop mip address.
    return true;
}

// UP restores the live stream stride before returning, but the shader and
// device retain the stride that the linker actually used for the draw.
template <class Memory>
bool ReadHistory44Link(const Memory& read, std::uint64_t device, std::uint64_t vertex,
                       std::uint64_t pixel) {
    constexpr std::uint32_t stride = kImmediateStride / sizeof(std::uint32_t);
    constexpr std::uint32_t control_mask = 0x7FFFFu;
    constexpr std::uint32_t history_control = 0x3063u;
    std::uint32_t vs_metadata, ps_metadata, vs_control, ps_control;
    if (!read.Word(vertex + 612, vs_metadata) || vs_metadata != 0x908u ||
        !read.Word(pixel + 72, ps_metadata) || ps_metadata != 0xFCu ||
        !read.Word(vertex + 592 + vs_metadata + 16, vs_control) ||
        !read.Word(pixel + 52 + ps_metadata + 16, ps_control) ||
        (vs_control & control_mask) != history_control || (ps_control & control_mask) != history_control)
        return false;

    // The ordinary world link retains its patched code at VS+40. Require
    // the cached declaration and stride to agree with the flush snapshot.
    std::uint8_t link_mode, flushed_stride, linked_stride;
    std::uint32_t active, declaration_key, linked_key, flags, fetch_count, code;
    if (!read.Byte(device + 10433, link_mode) || (link_mode & 1u) ||
        !read.Byte(device + 11424, flushed_stride) || flushed_stride != stride ||
        !read.Word(device + 11408, active) || !active ||
        !read.Word(std::uint64_t{active} + 32, declaration_key) || !declaration_key ||
        !read.Word(vertex + 12, linked_key) || linked_key != declaration_key ||
        !read.Byte(vertex + 24, linked_stride) || linked_stride != stride ||
        !read.Word(vertex + 588, flags) || !(flags & 0x80000000u) ||
        !read.Word(vertex + 52, fetch_count) || fetch_count != 4 ||
        !read.Word(vertex + 40, code) || !code || (code & 3u))
        return false;

    // The linker can reorder these four fetches and group them into mini fetches.
    // Match the input, output and lane mapping, independently of their order.
    struct Fetch {
        std::uint32_t destination, offset, attributes;
    };
    constexpr std::uint32_t signed_integer = (1u << 12) | (1u << 13);
    constexpr std::uint32_t mini_fetch = 1u << 30;
    constexpr std::uint32_t zero_xyz_keep_w = 0xF24u;
    constexpr std::array<Fetch, 4> expected{{
        {0, 3, (36u << 16) | signed_integer | 0xFC7u},  // float birth to Y
        {0, 4, (25u << 16) | signed_integer | 0x23Fu},  // int16 sign/corner to ZW
        {3, 0, (6u << 16) | zero_xyz_keep_w},           // anchor fallback
        {6, 0, (6u << 16) | zero_xyz_keep_w},           // velocity fallback
    }};
    std::array<std::array<std::uint32_t, 3>, expected.size()> fetches;
    if (!read.Copy(std::uint64_t{code} + 7 * sizeof(fetches[0]), fetches.data(), sizeof(fetches))) return false;

    std::uint32_t seen = 0;
    bool saw_full_fetch = false;
    for (const auto& fetch : fetches) {
        const auto first = std::byteswap(fetch[0]);
        const auto second = std::byteswap(fetch[1]);
        const auto third = std::byteswap(fetch[2]);
        const auto slot = ((first >> 20) & 31u) * 3 + ((first >> 25) & 3u);
        // VFETCH, with absolute source R0.x and an absolute destination.
        if ((first & 0xC00C0FFFu) != (1u << 19) || slot != 95u) return false;
        if (second & mini_fetch) {
            if (!saw_full_fetch) return false;
        } else {
            saw_full_fetch = true;
        }
        const auto match = std::ranges::find_if(expected, [&](const Fetch& entry) {
            return ((first >> 12) & 63u) == entry.destination &&
                   (second & ~mini_fetch) == entry.attributes && third == (stride | (entry.offset << 8));
        });
        if (match == expected.end()) return false;
        const auto bit = 1u << (match - expected.begin());
        if (seen & bit) return false;
        seen |= bit;
    }
    return true;
}

template <class Memory>
bool ReadTechnique(const Memory& read, const Draw& draw, EmitterDiagnostics& diagnostics,
                   billboard::Program& program) {
    const auto& owner = draw.source.pass;
    const auto device = std::uint64_t{owner.device};
    const auto engine = std::uint64_t{owner.batch.tag.bank.engine};
    std::uint32_t effect_id, effect, q, selector, table, technique, selected, list, pass;
    std::uint32_t vertex, pixel, active_vs, active_ps, bound_device;
    if (!draw.effect || !read.Word(0x825C97F0, effect_id) || effect_id >= 1024 ||
        !read.Word(engine + 4 * (7542 + effect_id), effect) || effect != draw.effect ||
        !read.Word(std::uint64_t{effect} + 260, q) || !q ||
        !read.Word(std::uint64_t{q} + 700, bound_device) || bound_device != device)
        return diagnostics.reject(Reject::effect);
    // 822A8F38 uses rotl16(selector) & 0xFFFC to address the technique table.
    const auto ordinary_selector = draw.immediate ? 0x0007FFFCu : 0x0003FFFCu;
    const auto history_selector = draw.immediate ? 0x000FFFFCu : 0x000BFFFCu;
    const auto expected_selector = draw.history ? history_selector : ordinary_selector;
    const auto technique_offset = std::rotl(expected_selector, 16) & 0xFFFCu;
    if (!read.Word(std::uint64_t{q} + 520, selector) || selector != expected_selector ||
        !read.Word(std::uint64_t{q} + 512, table) || !table ||
        !read.Word(std::uint64_t{table} + technique_offset, technique) || !technique ||
        !read.Word(std::uint64_t{q} + 516, selected) || selected != technique ||
        !read.Word(std::uint64_t{technique} + 12, list) || !list ||
        !read.Word(std::uint64_t{list} + 8, pass) || !pass)
        return diagnostics.reject(Reject::technique);
    if (!read.Word(std::uint64_t{pass} + 72, vertex) || !vertex ||
        !read.Word(std::uint64_t{pass} + 76, pixel) || !pixel ||
        !read.Word(vertex, vertex) || !vertex || !read.Word(pixel, pixel) || !pixel ||
        !read.Word(device + 12948, active_vs) || vertex != active_vs ||
        !read.Word(device + 12944, active_ps) || pixel != active_ps)
        return diagnostics.reject(Reject::programs);
    if (!read.Word(std::uint64_t{vertex} + 600, diagnostics.vertex_program_bytes) ||
        !read.Word(std::uint64_t{pixel} + 60, diagnostics.pixel_program_bytes))
        return diagnostics.reject(Reject::signature);
    program = {selector >> 16, diagnostics.vertex_program_bytes, diagnostics.pixel_program_bytes};
    if (!(draw.immediate ? billboard::MatchesProgram44(program) : billboard::MatchesProgram(program)))
        return diagnostics.reject(Reject::signature);
    if (billboard::MatchesHistoryProgram44(program) &&
        !ReadHistory44Link(read, device, vertex, pixel))
        return diagnostics.reject(Reject::layout);
    return true;
}

template <class Memory>
bool ReadBindings(const Memory& read, const Draw& draw, const EmitterRaster& raster,
                  std::uint32_t& elements, std::uint32_t& vb, std::uint32_t& ib) {
    const auto& pass = draw.source.pass;
    const auto child = std::uint64_t{draw.child};
    const auto device = std::uint64_t{pass.device};
    const auto engine = std::uint64_t{pass.batch.tag.bank.engine};
    auto& d = pass.batch.diagnostics;
    const auto& shape = pass.catalog.textures[draw.slot];
    const auto& fetch = raster.texture_fetch;
    const auto width = std::uint32_t{shape.width} - 1;
    const auto height = std::uint32_t{shape.height} - 1;
    const auto depth = std::uint32_t{shape.depth} - 1;
    if ((fetch[0] & 3) != 2 || (fetch[1] & 63) != shape.format || (fetch[1] & (1u << 10)) ||
        ((fetch[5] >> 9) & 3) != (shape.volume ? 2u : 1u)) return d.reject(Reject::texture_fetch);
    const auto dims = shape.volume ? width | (height << 11) | (depth << 22) : width | (height << 13);
    if (fetch[2] != dims) return d.reject(Reject::shape);

    std::uint32_t history, texture_id, image, texture, bound_texture, bound_vb, bound_ib, offset;
    std::uint32_t declaration_id, declaration_entry, declaration, bound_declaration;
    std::uint8_t stride_words;
    // An index addresses one of four vertices per element. Only the live
    // span must fit in the remaining capacity of the emission bank.
    if (!read.Word(child + 8, elements) || !elements || elements > billboard::detail::kMaxElements)
        return d.reject(Reject::element_count);
    if (!read.Word(child + 104, history)) return d.reject(Reject::history);
    if ((history != 0) != draw.history || (draw.history && draw.immediate && history != 1)) {
        ++d.history_unsupported;
        return d.reject(Reject::history);
    }
    if (draw.history) {
        // The atlas decodes BGRA8 and BC sprites into logical RGBA.
        const auto swizzle = shape.format == 6 ? 0x60Au : 0x688u;
        if ((fetch[0] & 0x3FCu) || (fetch[3] & 0x7FFFFu) != (swizzle << 1))
            return d.reject(Reject::texture_fetch);
    }
    if (!read.Word(child + 4, texture_id) || texture_id >= 2048 ||
        !read.Word(engine + 4 * (8942 + texture_id), image) || !image ||
        !read.Word(std::uint64_t{image} + 12, texture) || !texture) return d.reject(Reject::texture);
    if (!read.Word(device + 12704, bound_texture) || bound_texture != texture) return d.reject(Reject::binding);
    const auto declaration_key = draw.immediate && !draw.history ? 0x825C97ECu : 0x825C97E8u;
    if (!read.Word(declaration_key, declaration_id) || declaration_id >= 1024 ||
        !read.Word(engine + 4 * (8542 + declaration_id), declaration_entry) || !declaration_entry ||
        !read.Word(std::uint64_t{declaration_entry} + 8, declaration) || !declaration)
        return d.reject(Reject::declaration);
    if (!read.Word(device + 11408, bound_declaration) || declaration != bound_declaration)
        return d.reject(Reject::layout);
    if (draw.immediate) {
        std::uint8_t cpu;
        std::uint32_t selector;
        if (!read.Byte(std::uint64_t{draw.source.emitter} + 21, cpu) || !cpu ||
            !read.Word(child + 100, selector) || selector) return d.reject(Reject::selector_mismatch);
        // DrawIndexedPrimitiveUP copies from CPU pointers, independent of the
        // device's persistent stream and index bindings.
        if (!read.Word(child + 580, vb) || !vb || vb != draw.cpu_vb ||
            !read.Word(child + 584, ib) || !ib || ((vb | ib) & 3) ||
            draw.cpu_vertices != 4 * elements) return d.reject(Reject::streams);
        return true;
    }
    if (!read.Word(child + 572, vb) || !vb || !read.Word(child + 576, ib) || !ib ||
        !read.Word(device + 12532, bound_ib) || bound_ib != ib ||
        !read.Word(device + 12556, offset) || offset ||
        !read.Word(device + 12560, bound_vb) || bound_vb != vb) return d.reject(Reject::streams);
    if (!read.Byte(device + 12688, stride_words) || stride_words != 5) return d.reject(Reject::stride);
    return true;
}

template <class Memory>
bool ReadScreenHistory(const Memory& read, const Pass& pass, bool& repeat) {
    const auto engine = pass.batch.tag.bank.engine;
    const auto device = std::uint64_t{pass.device};
    auto& d = pass.batch.diagnostics;
    auto& diagnostics = d.history_detail;
    const auto reject_binding = [&](screen_history::Fault reason) {
        diagnostics.reject(reason);
        ++d.history_binding;
        return d.reject(Reject::history);
    };

    std::array<std::uint32_t, 6> fetch;
    if (!read.Copy(device + 1176, fetch.data(), sizeof(fetch)))
        return reject_binding(screen_history::Fault::binding);
    for (auto& word : fetch) word = std::byteswap(word);
    diagnostics.sample(fetch[0], fetch[1], fetch[2], fetch[3], fetch[4], fetch[5]);

    std::uint32_t effects, id, texture, bound;
    if (!screen_history::HistoryObject(read, engine, effects, id, texture) ||
        !read.Word(device + 12708, bound) || bound != texture)
        return reject_binding(screen_history::Fault::binding);

    const auto base = fetch[1] & screen_history::kPhysicalPageMask;
    const auto row_layout = fetch[0] & 0xFFC00000u;  // Pitch and tiling.
    const auto pitch = ((row_layout >> 22) & 0x1FFu) * 32;
    if (!base || (fetch[0] & 0x3FFu) != 2 ||
        (fetch[1] & 0x4FFu) != (0x80u | screen_history::kHistoryFormat) ||
        (fetch[5] & 0x600u) != 0x200u ||
        (fetch[3] & 0x7FFFFu) != (screen_history::kHistorySwizzle << 1))
        return reject_binding(screen_history::Fault::format);
    if (!pass.width || pass.width > 8192 || !pass.height || pass.height > 8192 || pitch < pass.width ||
        fetch[2] != ((pass.width - 1) | ((pass.height - 1) << 13)))
        return reject_binding(screen_history::Fault::dimensions);

    // RC3 uses wrap in VF_IN. Only accept the two symmetric U/V modes
    // that have an exact sampler at level zero in the Vulkan draw.
    constexpr std::uint32_t kClampXY = (2u << 10) | (2u << 13);
    constexpr std::uint32_t kLinear = (1u << 19) | (1u << 21);
    const auto mip_filter = (fetch[3] >> 23) & 3u;
    const auto address_xy = fetch[0] & (63u << 10);
    if ((address_xy != 0 && address_xy != kClampXY) ||
        (fetch[3] & (15u << 19)) != kLinear || (fetch[3] & (7u << 25)) ||
        mip_filter == 3 ||
        !screen_history::HasSeparateLevelZero(fetch[4], fetch[5], pass.width, pass.height)) {
        diagnostics.reject(screen_history::Fault::sampler);
        ++d.history_sampler;
        return d.reject(Reject::history);
    }

    repeat = address_xy == 0;
    const auto* proof = pass.screen_history;
    if (!proof) {
        // The pass hook already recorded the provenance failure.
        ++d.history_binding;
        return d.reject(Reject::history);
    }
    if (proof->lifetime != screen_history::CurrentLifetime())
        return reject_binding(screen_history::Fault::lifetime);
    if (proof->consumer != pass.batch.tag || proof->device != pass.device ||
        proof->camera != pass.camera || proof->color_target != pass.color_target)
        return reject_binding(screen_history::Fault::owner);
    if (proof->effects != effects || proof->texture_id != id || proof->texture.object != texture ||
        proof->texture.span.begin != base || proof->texture.row_layout != row_layout ||
        proof->texture.width != pass.width || proof->texture.height != pass.height)
        return reject_binding(screen_history::Fault::destination);
    return true;
}

template <class Memory>
bool ReadCamera(const Memory& read, const Pass& pass, billboard::Camera& out) {
    const auto camera = std::uint64_t{pass.camera};
    const auto device = std::uint64_t{pass.device};
    std::uint32_t active, x, y, width, height, color_target, depth_target;
    auto& d = pass.batch.diagnostics;
    if (!read.Word(std::uint64_t{pass.batch.tag.bank.engine} + 20424, active) || active != pass.camera ||
        !read.Word(device + 12536, color_target) || color_target != pass.color_target ||
        !read.Word(device + 12552, depth_target) || depth_target != pass.depth_target)
        return d.reject(Reject::target);
    if (!read.Word(device + 12808, x) || x || !read.Word(device + 12812, y) || y ||
        !read.Word(device + 12816, width) || width != pass.width ||
        !read.Word(device + 12820, height) || height != pass.height) return d.reject(Reject::viewport);
    if (!ReadFloats(read, camera + 308, out.view) || !ReadFloats(read, camera + 372, out.projection))
        return d.reject(Reject::matrices);
    return true;
}

// The world camera looks along +Z. For the guest's centred perspective,
// z_screen = scale * (P22*z + P32)/(P23*z + P33) + offset. The determinant
// gives the sign of its derivative, independent of z. Vulkan's own projection
// always puts the near plane at 0, so either matching comparison becomes LEQUAL.
template <class Memory>
bool WorldDepth(const Memory& read, const Pass& pass, const billboard::Camera& camera,
                const EmitterRaster& raster) {
    const auto& p = camera.projection;
    float scale;
    if (!detail::ReadFloat(read, std::uint64_t{pass.device} + 11608, scale)) return false;
    const double slope = scale * (double(p[10]) * p[15] - double(p[11]) * p[14]);
    const auto z = raster.depth & 0x77u;
    pass.batch.diagnostics.depth_flags |= (scale > 0 ? 1u : scale < 0 ? 2u : 4u) |
        (slope > 0 ? 8u : slope < 0 ? 16u : 32u);
    return (z == 0x32u && slope > 0) || (z == 0x62u && slope < 0);
}

template <class Memory>
bool ReadConstants(const Memory& read, const Draw& draw, billboard::Constants& out) {
    // Copy once at the device indexer. Unused scalar lanes can still contain
    // data from a previous program, so decode only the inputs this VS uses.
    std::array<std::array<std::uint32_t, 4>, 134> shadow;
    const auto device = std::uint64_t{draw.source.pass.device};
    if (!read.Copy(device + kVertexConstants, shadow.data(), sizeof(shadow))) return false;
    const auto scalar = [&](std::size_t reg, std::size_t lane, float& value) {
        const auto word = std::byteswap(shadow[reg][lane]);
        if ((word & 0x7F800000u) == 0x7F800000u) return false;
        value = std::bit_cast<float>(word);
        return true;
    };
    const auto vector = [&](std::size_t reg, Float4& value) {
        for (std::size_t i = 0; i < value.size(); ++i) {
            if (!scalar(reg, i, value[i])) return false;
        }
        return true;
    };
    const auto vectors = [&](std::size_t first, auto& rows) {
        for (std::size_t i = 0; i < rows.size(); ++i) {
            if (!vector(first + i, rows[i])) return false;
        }
        return true;
    };
    // textured_1 uses view and projection, and gets the current emitter
    // translation from P+96. The later parameters advance by one register.
    const std::size_t shift = draw.immediate ? 1 : 0;
    if (!vectors(draw.immediate ? 4 : 0, out.projection) ||
        !vectors(draw.immediate ? 0 : 4, out.world_view) ||
        !scalar(8, 0, out.phase) || !scalar(9, 0, out.resistance_start) ||
        !scalar(10, 0, out.resistance) || !scalar(11, 0, out.duration) ||
        !scalar(12, 0, out.gravity_accel) || !vector(13, out.gravity_vector) ||
        !scalar(15 - shift, 0, out.spin_start) || !scalar(16 - shift, 0, out.spin_range) ||
        !scalar(59 - shift, 0, out.particle_scale) || !vectors(38 - shift, out.color) ||
        !vectors(60 - shift, out.offsets) || !vectors(64 - shift, out.uv) ||
        !vectors(68 - shift, out.spin) || !vector(132 - shift, out.multiplier)) return false;
    if (draw.immediate) {
        if (!ReadFloats(read, std::uint64_t{draw.source.emitter} + 96, out.origin)) return false;
    } else if (!vector(14, out.origin)) {
        return false;
    }
    for (std::size_t i = 0; i < out.scale.size(); ++i) {
        if (!scalar(17 - shift + i, 0, out.scale[i])) return false;
    }

    auto& d = draw.source.pass.batch.diagnostics;
    if (draw.source.pass.catalog.textures[draw.slot].volume) {
        std::uint32_t cycles;
        if (!scalar(133 - shift, 0, out.volume_cycles) ||
            !read.Word(std::uint64_t{draw.child} + 76, cycles) ||
            static_cast<float>(std::bit_cast<std::int32_t>(cycles)) != out.volume_cycles)
            return d.reject(Reject::volume_phase);
    }
    // Cross-check the tables loaded from this child and the world-pass bases.
    const auto child = std::uint64_t{draw.child};
    std::array<float, 21> scale;
    std::array<float, 84> rgba;
    std::array<float, 16> offsets, uv;
    if (!ReadFloats(read, child + 456, scale) || !Near(scale, out.scale) ||
        !ReadFloats(read, child + 120, rgba) || !ReadFloats(read, 0x825DAFB0, offsets) ||
        !ReadFloats(read, 0x825DAFF0, uv)) return d.reject(Reject::curve);
    for (std::size_t i = 0; i < rgba.size(); ++i) {
        if (!Near(rgba[i], out.color[i / 4][i % 4])) return d.reject(Reject::palette);
    }
    for (std::size_t i = 0; i < offsets.size(); ++i) {
        if (!Near(offsets[i], out.offsets[i / 4][i % 4]) ||
            !Near(uv[i], out.uv[i / 4][i % 4])) return d.reject(Reject::corners);
    }
    return true;
}

template <class Memory>
bool BufferSpan(const Memory& read, std::uint32_t object, std::uint32_t start,
                std::uint32_t size, bool indices, std::uint64_t& out) {
    std::uint32_t address, flags, size_flags;
    const auto resource = std::uint64_t{object};
    if (!read.Word(resource + 12, address) || !read.Word(resource + 16, size_flags) ||
        !read.Word(resource, flags) ||
        (flags & 0x00070000u) != (indices ? 0x00020000u : 0x00010000u) ||
        (indices && ((flags & 0x80000000u) || (address & 3)))) return false;

    // RC3's particle setup locks both resources without the 0x10 alias flag.
    // The data word is the allocator's VA. The VB constructor tags its low bits.
    const auto bytes = size_flags & 0x03FFFFFCu;
    address &= ~3u;
    if (address < 0xA0000000u || !size || start > bytes || size > bytes - start) return false;
    const auto first = std::uint64_t{address} + start;
    const auto last = first + size - 1;
    // The SDK ends the E... allocation heap at 0xFFD00000. A/C/E each
    // have their own page table, and a resource span stays in one heap.
    if (last >= 0xFFD00000ull || (address >> 29) != (last >> 29)) return false;

    // Check the allocator VA against the physical address encoded for the GPU.
    // The E... window has a 4 KiB physical bias. Copy checks the actual VA's
    // commit and read permission for each page.
    const auto physical = (address & 0x1FFFFFFFu) + (address >= 0xE0000000u ? 0x1000u : 0u);
    if (read.Physical(address) != physical || read.Physical(first) != physical + start ||
        read.Physical(last) != physical + start + size - 1) return false;
    out = first;
    return true;
}

inline bool DecodeVertices(const std::uint32_t* words, std::array<billboard::Vertex20, 4>& vertices) {
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        auto& vertex = vertices[i];
        const auto base = 5 * i;
        for (std::size_t j = 0; j < 4; ++j) {
            const auto word = std::byteswap(words[base + j]);
            if ((word & 0x7F800000u) == 0x7F800000u) return false;
            auto& value = j < 3 ? vertex.velocity[j] : vertex.birth;
            value = std::bit_cast<float>(word);
        }
        const auto packed = std::byteswap(words[base + 4]);
        vertex.corner = std::uint16_t(packed >> 16);
        vertex.spin_sign = std::bit_cast<std::int16_t>(std::uint16_t(packed));
    }
    return true;
}

inline bool DecodeVertices(const std::uint32_t* words, std::array<billboard::Vertex44, 4>& vertices) {
    const auto scalar = [](std::uint32_t word, float& value) {
        word = std::byteswap(word);
        if ((word & 0x7F800000u) == 0x7F800000u) return false;
        value = std::bit_cast<float>(word);
        return true;
    };
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        auto& vertex = vertices[i];
        const auto* input = words + 11 * i;
        if (!scalar(input[3], vertex.birth)) return false;
        const auto packed = std::byteswap(input[4]);
        vertex.corner = std::uint16_t(packed >> 16);
        vertex.spin_sign = std::bit_cast<std::int16_t>(std::uint16_t(packed));
        for (std::size_t j = 0; j < 3; ++j) {
            if (!scalar(input[5 + j], vertex.anchor[j]) ||
                !scalar(input[8 + j], vertex.velocity[j])) return false;
        }
    }
    return true;
}

inline bool DecodeHistory44Vertices(const std::uint32_t* words,
                                    std::array<billboard::Vertex44, 4>& vertices) {
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        const auto* input = words + (kImmediateStride / sizeof(std::uint32_t)) * i;
        const auto birth = std::byteswap(input[3]);
        if ((birth & 0x7F800000u) == 0x7F800000u) return false;
        const auto packed = std::byteswap(input[4]);
        vertices[i] = {{}, {}, std::bit_cast<float>(birth), std::uint16_t(packed >> 16),
                       std::bit_cast<std::int16_t>(std::uint16_t(packed))};
    }
    return true;
}

// The normal selector does not imply a single draw. The cyclic path can emit
// the tail and then the head without rebinding the shader or advancing its clock.
inline bool TrackRange(Draw& draw, const billboard::Range& range, std::uint32_t elements) {
    if (draw.immediate) {
        if (draw.site == kParticleImmediateTailCaller) {
            if (draw.observed_sites || !range.first || range.count != elements - range.first) return false;
            draw.observed_sites = 2;
            draw.tail_first = range.first;
            return true;
        }
        // 822A76B4 also handles the ordinary immediate draw. Only a head
        // following a tail requires cycle and must end before that tail.
        if (draw.site != kParticleImmediateBaseCaller || range.first ||
            (draw.observed_sites & ~2u) ||
            (draw.observed_sites && (!draw.source.cycle || range.count > draw.tail_first))) return false;
        draw.observed_sites |= 4;
        return true;
    }
    if (draw.site == kParticleIndexedCaller) {
        if (draw.observed_sites) return false;
        draw.observed_sites = 1;
        return true;
    }
    if (draw.site == kParticleTailCaller) {
        if (draw.observed_sites || range.count != elements - range.first) return false;
        draw.observed_sites = 2;
        draw.tail_first = range.first;
        return true;
    }
    if (draw.site != kParticleHeadCaller || !draw.source.cycle || range.first ||
        (draw.observed_sites & ~2u) || ((draw.observed_sites & 2u) && range.count > draw.tail_first)) return false;
    draw.observed_sites |= 4;
    return true;
}

inline bool ReadRange(Draw& draw, std::uint32_t elements, std::uint32_t ib, billboard::Range& range) {
    auto first_index = draw.first_index;
    if (draw.immediate) {
        if (!ParticleImmediateSite(draw.site) || draw.cpu_ib < ib) return false;
        const auto offset = std::uint64_t{draw.cpu_ib} - ib;
        if (offset % 12 || offset >= 12u * elements) return false;
        first_index = static_cast<std::uint32_t>(offset / 2);
    }
    return billboard::DecodeRange(first_index, draw.index_count, elements, range) &&
           TrackRange(draw, range, elements);
}

template <class Memory>
bool ReadCameraFade(const Memory& read, const Draw& draw, const billboard::Camera& camera,
                    const billboard::Constants& constants, EmitterDepthFade& fade) {
    const auto parent = std::uint64_t{draw.source.emitter};
    const auto active = std::uint64_t{draw.source.pass.camera};
    auto& diagnostics = draw.source.pass.batch.diagnostics;
    Float4 anchor, rgba;
    // Weapon roots inherit w = 1 +/- a few ulps from the inverted bind matrix.
    if (!ReadFloats(read, parent + 96, anchor) || !Near(anchor[3], 1.f) ||
        !ReadFloats(read, parent + 32, rgba) ||
        !detail::ReadFloat(read, active + 512, fade.near_z) ||
        !detail::ReadFloat(read, active + 516, fade.far_z) ||
        !(fade.far_z > fade.near_z)) return diagnostics.reject(Reject::fade_inputs);

    // The guest transforms the translation row as a vector. In the 20-byte
    // program the resulting value is c14, before velocity and gravity.
    Float4 view_anchor{};
    const auto& view = camera.view;
    for (std::size_t i = 0; i < view_anchor.size(); ++i) {
        view_anchor[i] = (anchor[0] * view[i] + anchor[1] * view[4 + i]) +
                         (anchor[2] * view[8 + i] + anchor[3] * view[12 + i]);
    }
    if (!billboard::detail::Finite(view_anchor) || !Near(view_anchor, constants.origin))
        return diagnostics.reject(Reject::fade_origin);
    const float span = fade.far_z - fade.near_z;
    if (!billboard::detail::Finite(span)) return diagnostics.reject(Reject::fade_inputs);
    const float ratio = (fade.far_z - constants.origin[2]) / span;
    if (!billboard::detail::Finite(ratio)) return diagnostics.reject(Reject::fade_inputs);
    const float factor = std::min(1.f, ratio);
    const Float4 effective{rgba[0], rgba[1], rgba[2], rgba[3] * factor};
    if (!billboard::detail::Finite(effective) ||
        !Near(effective, constants.multiplier)) return diagnostics.reject(Reject::fade_alpha);
    fade.anchor = {anchor[0], anchor[1], anchor[2]};
    fade.base_alpha = rgba[3];
    return true;
}

// Prepared44 checks the effective c131 against the current emitter, including
// the unattenuated RGBA when P+23 is clear.
template <class Memory>
bool ReadCameraFade(const Memory& read, const Draw& draw, const billboard::Constants& constants,
                    billboard::Opacity44& opacity, EmitterDepthFade& fade) {
    const auto parent = std::uint64_t{draw.source.emitter};
    const auto active = std::uint64_t{draw.source.pass.camera};
    auto& diagnostics = draw.source.pass.batch.diagnostics;
    std::uint8_t fade_flag;
    if (!read.Byte(parent + 23, fade_flag) || (fade_flag != 0) != draw.source.camera_fade ||
        !ReadFloats(read, parent + 32, opacity.base_rgba))
        return diagnostics.reject(Reject::fade_inputs);
    opacity.camera_fade = fade_flag != 0;
    if (!opacity.camera_fade) return true;
    if (!detail::ReadFloat(read, active + 512, opacity.near_z) ||
        !detail::ReadFloat(read, active + 516, opacity.far_z) || !(opacity.far_z > opacity.near_z))
        return diagnostics.reject(Reject::fade_inputs);
    fade.anchor = {constants.origin[0], constants.origin[1], constants.origin[2]};
    fade.base_alpha = opacity.base_rgba[3];
    fade.near_z = opacity.near_z;
    fade.far_z = opacity.far_z;
    return true;
}

inline bool StoreQuad(const Draw& draw, std::uint32_t element, const billboard::Quad& value,
                      std::uint16_t raster, std::uint16_t fade, EmitterQuad& out) {
    out.center = value.center;
    out.rgba = value.rgba;
    out.size = value.side;
    out.phase = value.phase;
    out.duration = value.duration;
    out.emitter_id = draw.source.id;
    out.child = std::uint16_t(draw.ordinal);
    out.element = std::uint16_t(element);
    out.material = static_cast<EmitterMaterial>(draw.slot);
    out.raster_index = raster;
    out.depth_fade = fade;
    out.curve_alpha = value.curve_alpha;
    out.volume_z = value.volume_z;
    for (std::size_t i = 0; i < 2; ++i) {
        out.right[i] = 0.5f * (value.offsets[1][i] - value.offsets[0][i]);
        out.up[i] = 0.5f * (value.offsets[0][i] - value.offsets[2][i]);
        if (!Near(value.offsets[0][i], -out.right[i] + out.up[i]) ||
            !Near(value.offsets[1][i], out.right[i] + out.up[i]) ||
            !Near(value.offsets[2][i], -out.right[i] - out.up[i]) ||
            !Near(value.offsets[3][i], out.right[i] - out.up[i])) return false;
    }
    return true;
}

template <class Memory>
EmitterFault ObserveRange(const Memory& read, Draw& draw) {
    auto& source = draw.source;
    auto& batch = source.pass.batch;
    auto& d = batch.diagnostics;
    const auto failed = [&](EmitterFault fault, Reject reason) {
        d.reject(reason);
        return fault;
    };
    ++d.emitted;
    if (source.age < 32) d.drawn_ages |= 1u << source.age;
    if (!SameIdentity(read, source)) return EmitterFault::identity;
    if (draw.history) {
        EmitterBank bank;
        std::uint32_t child;
        if (!ReadBank(read, batch.tag.bank.engine, bank) || bank != batch.tag.bank ||
            !ReadVectorSlot(read, std::uint64_t{source.descriptor} + 16, draw.ordinal, child, 64) ||
            child != draw.child)
            return failed(EmitterFault::identity, Reject::child);
    }
    std::uint8_t fade_flag;
    if (!read.Byte(std::uint64_t{source.descriptor} + 12, fade_flag) ||
        (fade_flag != 0) != source.camera_fade)
        return failed(EmitterFault::parameters, Reject::fade_inputs);
    EmitterMaterialState state;
    state.material = static_cast<EmitterMaterial>(draw.slot);
    state.history = draw.history;
    if (!ReadRaster(read, source.pass.device, state.raster)) return EmitterFault::raster;
    d.raster_sample = state.raster;
    d.raster_read = true;
    std::uint32_t operation, src, dst;
    const auto child = std::uint64_t{draw.child};
    if (!read.Word(child + 88, operation) || !read.Word(child + 92, src) || !read.Word(child + 96, dst))
        return failed(EmitterFault::raster, Reject::operation);
    const auto blend = DescribeEmitterBlend(operation, src, dst);
    const bool blend_profile = blend != EmitterBlend::unsupported;
    if (!blend_profile) {
        ++d.blend_unknown_ranges;
        // Unknown ADD factors still collect the independent binding and technique diagnostics.
        if (operation != 0) return failed(EmitterFault::raster, Reject::operation);
    }
    const bool extended = blend_profile && blend >= EmitterBlend::reverse_one;
    const auto blend_index = static_cast<unsigned>(blend);
    if (extended) ++d.blend_observed_ranges[blend_index - kFirstExtendedBlend];
    const bool blend_matches = blend_profile && ClassifyEmitterBlend(state.raster) == blend;
    if (blend_profile && !blend_matches) ++d.blend_state_mismatch_ranges;
    // Both submission paths require a triangle list (type 4). In this mode
    // PA_SU_SC_MODE_CNTL.multi_prim_ib_ena (bit 21) does not restart strips.
    // Still check the complete index pattern of each two-triangle quad.
    const bool history44_control = !draw.history || !draw.immediate ||
        ((state.raster.color_control & 31u) == 14u &&
         std::abs(std::bit_cast<float>(state.raster.alpha_ref) - 1.f / 255.f) <= 1e-6f);
    const bool raster_ok = blend_matches && history44_control &&
                           !(state.raster.depth & 4) && (state.raster.polygon & 3u) != 3u &&
                           (state.raster.mode & 7) == 4;
    std::uint32_t elements, vb, ib;
    // Check the independent bindings and program even if one of them fails.
    // Gate table reads and reconstruction on all three.
    const bool bindings = ReadBindings(read, draw, state.raster, elements, vb, ib);
    billboard::Program program;
    const bool technique = ReadTechnique(read, draw, d, program);
    if (draw.history && !bindings) ++d.history_binding;
    if (draw.history && !technique) ++d.history_unsupported;
    const bool linked_history44 = technique && billboard::MatchesHistoryProgram44(program);
    if (!raster_ok) return failed(EmitterFault::raster, blend_profile ? Reject::raster : Reject::operation);
    if (!bindings) return EmitterFault::bindings;
    if (!technique) return EmitterFault::technique;
    billboard::Range range;
    if (!ReadRange(draw, elements, ib, range)) return EmitterFault::range;
    d.drawn_elements += range.count;
    d.peak_range_quads = std::max(d.peak_range_quads, range.count);
    if (range.count > batch.quads.size() - batch.count) {
        ++d.quad_capacity_drops;
        return EmitterFault::capacity;
    }

    billboard::Camera camera;
    if (!ReadCamera(read, source.pass, camera)) return EmitterFault::camera_target;
    if (draw.history && !ReadScreenHistory(read, source.pass, state.repeat_history)) return EmitterFault::bindings;
    const bool visible_depth = WorldDepth(read, source.pass, camera, state.raster);
    if (!visible_depth) d.reject(Reject::depth_mapping);
    billboard::Constants constants;
    if (!ReadConstants(read, draw, constants)) return failed(EmitterFault::parameters, Reject::constants);
    const auto fade_index = source.camera_fade ? batch.fade_count : kNoEmitterFade;
    EmitterDepthFade fade;

    const auto finish = [&]<class Vertex, std::uint32_t WordsPerVertex>(const auto& prepared) -> EmitterFault {
        for (std::size_t i = 0; i < state.uv.size(); ++i)
            state.uv[i] = {constants.uv[i][0], constants.uv[i][1]};
        std::uint16_t material_index = 0;
        while (material_index < batch.material_count && batch.materials[material_index] != state) ++material_index;
        if (material_index == batch.materials.size()) {
            ++d.material_capacity_drops;
            return EmitterFault::capacity;
        }

        constexpr std::uint32_t quad_bytes = 4 * WordsPerVertex * sizeof(std::uint32_t);
        std::uint64_t vertex_address, index_address;
        if constexpr (WordsPerVertex == kImmediateStride / 4) {
            constexpr std::uint64_t guest_end = std::uint64_t{1} << 32;
            if (std::uint64_t{vb} + std::uint64_t{quad_bytes} * elements > guest_end)
                return failed(EmitterFault::buffers, Reject::vertex_buffer);
            if (std::uint64_t{ib} + 12ull * elements > guest_end)
                return failed(EmitterFault::buffers, Reject::index_buffer);
            vertex_address = std::uint64_t{vb} + quad_bytes * range.first;
            index_address = draw.cpu_ib;
        } else {
            if (!BufferSpan(read, vb, quad_bytes * range.first, quad_bytes * range.count, false, vertex_address))
                return failed(EmitterFault::buffers, Reject::vertex_buffer);
            if (!BufferSpan(read, ib, 2 * draw.first_index, 2 * draw.index_count, true, index_address))
                return failed(EmitterFault::buffers, Reject::index_buffer);
        }

        constexpr std::uint32_t block_quads = 16;
        std::array<std::array<std::uint32_t, 4 * WordsPerVertex>, block_quads> vertex_words;
        std::array<std::array<std::uint16_t, 6>, block_quads> index_words;
        constexpr auto index_bytes = sizeof(index_words[0]);
        static_assert(sizeof(vertex_words[0]) == quad_bytes && index_bytes == 12);
        static_assert(sizeof(vertex_words) + sizeof(index_words) <= 3 * 1024);
        for (std::uint32_t first = 0; first < range.count; first += block_quads) {
            const auto count = std::min(block_quads, range.count - first);
            if (!read.Copy(vertex_address + quad_bytes * first, vertex_words.data(), quad_bytes * count))
                return failed(EmitterFault::buffers, Reject::vertex_copy);
            if (!read.Copy(index_address + index_bytes * first, index_words.data(), index_bytes * count))
                return failed(EmitterFault::buffers, Reject::index_copy);

            for (std::uint32_t offset = 0; offset < count; ++offset) {
                std::array<Vertex, 4> vertices;
                billboard::Quad quad;
                bool decoded;
                if constexpr (WordsPerVertex == kImmediateStride / 4) {
                    decoded = linked_history44 ? DecodeHistory44Vertices(vertex_words[offset].data(), vertices) :
                                                 DecodeVertices(vertex_words[offset].data(), vertices);
                } else {
                    decoded = DecodeVertices(vertex_words[offset].data(), vertices);
                }
                if (!decoded)
                    return failed(EmitterFault::buffers, Reject::vertices);
                auto& indices = index_words[offset];
                for (auto& index : indices) index = std::byteswap(index);
                // Both evaluators check the six absolute indices and the four corners.
                const auto i = first + offset;
                const auto element = range.first + i;
                if (!billboard::Evaluate(prepared, element, vertices, indices, quad, d) || quad.uv != state.uv)
                    return failed(EmitterFault::parameters, Reject::evaluate);
                if (!StoreQuad(draw, element, quad, material_index, fade_index, batch.quads[batch.count + i]))
                    return failed(EmitterFault::parameters, Reject::store);
            }
        }
        if (!visible_depth) return EmitterFault::raster;
        if (draw.history && source.pass.screen_history->lifetime != screen_history::CurrentLifetime()) {
            d.history_detail.reject(screen_history::Fault::lifetime);
            ++d.history_binding;
            return failed(EmitterFault::bindings, Reject::history);
        }
        if (material_index == batch.material_count) batch.materials[batch.material_count++] = state;
        if (fade_index != kNoEmitterFade) batch.fades[batch.fade_count++] = fade;
        batch.count += range.count;
        d.accepted_elements += range.count;
        if (draw.history) {
            ++d.history_committed;
            d.history_quads += range.count;
        }
        if (extended) ++d.blend_delivered_ranges[blend_index - kFirstExtendedBlend];
        if (source.age < 32) d.accepted_ages |= 1u << source.age;
        return EmitterFault::none;
    };

    if (draw.immediate) {
        if (fade_index != kNoEmitterFade && fade_index >= batch.fades.size()) {
            ++d.fade_capacity_drops;
            return EmitterFault::capacity;
        }
        billboard::Opacity44 opacity;
        if (!ReadCameraFade(read, draw, constants, opacity, fade)) return EmitterFault::parameters;
        billboard::Prepared44 prepared;
        if (!billboard::Prepare(program, constants, camera, opacity, prepared, d))
            return failed(EmitterFault::parameters, Reject::prepare);
        return finish.template operator()<billboard::Vertex44, kImmediateStride / 4>(prepared);
    }

    billboard::Prepared prepared;
    if (!billboard::Prepare(program, constants, camera, prepared, d))
        return failed(EmitterFault::parameters, Reject::prepare);
    if (source.camera_fade) {
        if (fade_index >= batch.fades.size()) {
            ++d.fade_capacity_drops;
            return EmitterFault::capacity;
        }
        if (!ReadCameraFade(read, draw, camera, constants, fade)) return EmitterFault::parameters;
    }
    return finish.template operator()<billboard::Vertex20, 5>(prepared);
}

inline void RecordFault(EmitterDiagnostics& diagnostics, EmitterFault fault) {
    if (fault == EmitterFault::none) return;
    diagnostics.fault = fault;
    ++diagnostics.dropped_ranges;
    switch (fault) {
        case EmitterFault::identity: ++diagnostics.identity; break;
        case EmitterFault::raster: ++diagnostics.raster; break;
        case EmitterFault::bindings: ++diagnostics.bindings; break;
        case EmitterFault::technique: ++diagnostics.technique; break;
        case EmitterFault::camera_target: ++diagnostics.camera; break;
        case EmitterFault::capacity: ++diagnostics.overflow; break;
        case EmitterFault::range: ++diagnostics.range; break;
        case EmitterFault::buffers: ++diagnostics.buffers; break;
        case EmitterFault::duplicate: ++diagnostics.duplicates; break;
        case EmitterFault::parameters: ++diagnostics.parameters; break;
        case EmitterFault::none: break;
    }
}

}  // namespace emitter
}  // namespace n3::mission

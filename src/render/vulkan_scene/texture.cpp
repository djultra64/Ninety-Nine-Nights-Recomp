#include "scene.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <string>

// .36T entry: big-endian header, GPU fetch descriptor at +24, tiled texels at +4096.
// Only level 0 is decoded. Colour bytes keep the stored gamma.

namespace n3::vk_scene {
namespace {

using Bytes = std::span<const std::uint8_t>;
using Texel = std::array<std::uint8_t, 4>;

constexpr std::size_t header_size = 4096;
constexpr std::uint32_t tile_blocks = 32;

[[noreturn]] void fail(const char* reason) {
    throw std::runtime_error(std::string("36T texture: ") + reason);
}

// Big-endian reads also undo the console's swap16 (BC) storage order.
std::uint32_t be16(const std::uint8_t* p) { return p[0] << 8 | p[1]; }
std::uint32_t be32(const std::uint8_t* p) { return be16(p) << 16 | be16(p + 2); }

struct Layout {
    std::uint32_t format, width, height, layers, depth;
    std::size_t layer_bytes;
    std::uint32_t block_size, block_log2;     // Texels per block side, log2 of bytes per block.
    std::uint32_t columns, rows, tile_pitch;  // Blocks, blocks, 32x32 block tiles.
    bool volume;
};

// The only volumes required here are the base-only BC3 ones of Ryvius.fx: 128x128
// with 4 or 8 slices. The caller has checked type, signs, tiling and base address.
Layout read_volume(const std::array<std::uint32_t, 6>& fetch, std::uint32_t declared,
                   std::size_t available) {
    // Sizes are stored minus one: 11-bit width and height, 10-bit depth.
    const std::uint32_t depth = (fetch[2] >> 22) + 1;
    if ((fetch[2] & 0x3FFFFF) != (127u | 127u << 11) || (depth != 4 && depth != 8))
        fail("unexpected volume size");
    // Format BC3, swap16 and not stacked.
    if ((fetch[1] & 0x4FF) != (20u | 1u << 6)) fail("unexpected volume format");
    // Pitch of 128 texels, XYZW without number format or bias, 3D and no mips.
    if ((fetch[0] >> 22 & 0x1FF) != 4 || (fetch[3] & 0x7FFFF) != 0x688u << 1 || fetch[5] != 0x400)
        fail("unexpected volume layout");

    Layout out{};
    out.format = 20;
    out.width = out.height = 128;
    out.layers = 1;
    out.depth = depth;
    out.block_size = 4;
    out.block_log2 = 4;
    out.columns = out.rows = tile_blocks;
    out.tile_pitch = 1;
    out.layer_bytes = std::size_t{tile_blocks} * tile_blocks * depth << out.block_log2;
    out.volume = true;
    if (available != out.layer_bytes || declared != available) fail("unexpected volume payload");
    return out;
}

// Particle volumes use BC2/BC3 with the same 16-byte blocks and swap16 as Ryvius,
// and SOULTWINKLE uses BC1.
Layout read_particle_volume(const std::array<std::uint32_t, 6>& fetch, std::uint32_t declared,
                            std::size_t available) {
    Layout out{};
    out.format = fetch[1] & 0x3F;
    // R8 swizzled to (0,0,0,R). One logical slice in a four-slice tile.
    if (fetch == std::array<std::uint32_t, 6>{0x82000002, 2, 0x7F8FF, 0x248, 0, 0x400}) {
        out.width = out.height = out.columns = out.rows = 256;
        out.layers = out.depth = out.block_size = 1;
        out.tile_pitch = out.width / tile_blocks;
        out.volume = true;
        out.layer_bytes = 256 * 256 * 4;
        if (declared != out.layer_bytes || available != out.layer_bytes)
            fail("unexpected volume mask length");
        return out;
    }
    if (out.format < 18 || out.format > 20 || fetch[1] != (out.format | 1u << 6) ||
        (fetch[3] & 0x7FFFF) != 0x688u << 1)
        fail("unsupported particle volume format");

    out.width = (fetch[2] & 0x7FF) + 1;
    out.height = (fetch[2] >> 11 & 0x7FF) + 1;
    out.depth = (fetch[2] >> 22) + 1;
    if (out.width != out.height || out.depth > 64 ||
        (out.width != 32 && out.width != 64 && out.width != 128 && out.width != 256))
        fail("unexpected particle volume size");
    const auto pitch = (fetch[0] >> 22 & 0x1FF) * 32;
    if (pitch != std::max(128u, out.width)) fail("unexpected particle volume pitch");

    out.layers = 1;
    out.volume = true;
    out.block_size = 4;
    out.block_log2 = out.format == 18 ? 3 : 4;
    out.columns = out.width / out.block_size;
    out.rows = out.height / out.block_size;
    out.tile_pitch = pitch / out.block_size / tile_blocks;
    const auto padded_rows = (out.rows + tile_blocks - 1) / tile_blocks * tile_blocks;
    const auto padded_depth = (out.depth + 3) / 4 * 4;
    out.layer_bytes = (std::size_t{pitch / out.block_size} * padded_rows * padded_depth)
                      << out.block_log2;

    const bool base_only = fetch[4] == 0 && fetch[5] == 0x400 && available == out.layer_bytes;
    // The mipped entries (including depth two, padded to four slices) share a tail
    // length and a page address relative to the start of texels. Decode only
    // the separate level zero. The packed tail begins below level zero. STONES16_N
    // is half as wide and four times as deep, with one level less.
    constexpr std::size_t stored_mip_bytes = 192 * 1024;
    const bool wide = out.width == 128 && (out.depth == 2 || out.depth == 4 || out.depth == 8);
    const bool known_mips = out.format == 20 && (wide || (out.width == 64 && out.depth == 16)) &&
        fetch[4] == ((wide ? 7u : 6u) << 6) &&
        fetch[5] == (out.layer_bytes | 0xC00u) && available == out.layer_bytes + stored_mip_bytes;
    if (declared != available || (!base_only && !known_mips))
        fail("unexpected particle volume storage");
    return out;
}

Layout read_layout(Bytes payload, bool allow_volume_and_cube, bool particle = false) {
    if (payload.size() <= header_size) fail("truncated header");
    std::array<std::uint32_t, 6> fetch;
    for (std::size_t i = 0; i < fetch.size(); ++i) fetch[i] = be32(&payload[24 + i * 4]);
    const std::size_t available = payload.size() - header_size;
    if (be32(payload.data()) > available) fail("truncated texels");

    if ((fetch[0] & 3) != 2) fail("not a texture descriptor");
    if (fetch[0] >> 2 & 0xFF) fail("signed or gamma channels are unsupported");
    if (!(fetch[0] >> 31)) fail("linear storage is unsupported");
    if (fetch[1] >> 12) fail("unexpected base address");
    const auto dimension = fetch[5] >> 9 & 3;
    if (dimension == 2) {
        if (particle) return read_particle_volume(fetch, be32(payload.data()), available);
        // The orbs of the epilogues bring one of 32 slices, in the layout of the particles.
        if (allow_volume_and_cube && fetch[2] >> 22 == 31)
            return read_particle_volume(fetch, be32(payload.data()), available);
        if (allow_volume_and_cube) return read_volume(fetch, be32(payload.data()), available);
    }
    const bool cube = allow_volume_and_cube && dimension == 3;
    if (!cube && dimension != 1) fail("unsupported texture dimension");
    if (fetch[1] >> 10 & 1 || (fetch[2] >> 26) != (cube ? 5u : 0u))
        fail("unexpected layer count");

    Layout out{};
    out.layers = cube ? 6 : 1;
    out.depth = 1;
    out.format = fetch[1] & 0x3F;
    std::uint32_t endian = 1, swizzle = 0x688;  // swap16, XYZW.
    switch (out.format) {
        case 6: out.block_size = 1, out.block_log2 = 2, endian = 2, swizzle = 0x60A; break;  // ZYXW.
        case 18: out.block_size = 4, out.block_log2 = 3; break;
        case 19:
        case 20: out.block_size = 4, out.block_log2 = 4; break;
        default: fail("unsupported format");
    }
    if ((fetch[1] >> 6 & 3) != endian) fail("unsupported byte order");
    // Number format, swizzle and exponent bias together.
    if ((fetch[3] & 0x7FFFF) != swizzle << 1) fail("unsupported swizzle or number format");

    out.width = (fetch[2] & 0x1FFF) + 1;
    out.height = (fetch[2] >> 13 & 0x1FFF) + 1;
    // Such a level 0 sits at an offset inside the mip tail. No known mission texture needs it.
    if (fetch[5] >> 11 & 1 && std::min(out.width, out.height) <= 16)
        fail("level 0 in a packed mip tail is unsupported");
    const std::uint32_t pitch = (fetch[0] >> 22 & 0x1FF) * 32;
    if (pitch < out.width) fail("pitch is smaller than the width");

    out.columns = (out.width + out.block_size - 1) / out.block_size;
    out.rows = (out.height + out.block_size - 1) / out.block_size;
    out.tile_pitch = (pitch / out.block_size + tile_blocks - 1) / tile_blocks;
    // Every tile is self-contained, so this bounds all the addresses that tiled_offset returns.
    const std::size_t tiles = std::size_t{out.tile_pitch} * ((out.rows + tile_blocks - 1) / tile_blocks);
    out.layer_bytes = tiles << (10 + out.block_log2);
    if (out.layer_bytes > available / out.layers) fail("level 0 exceeds the payload");
    // All the cubes have six consecutive tiled faces at level zero. The two
    // shared environment maps, BC1 and BC2, also store a mip tail after the
    // six base faces, which is deliberately excluded from the face stride.
    const auto base_bytes = out.layer_bytes * out.layers;
    const bool valid_cube =
        out.format == 18 ? (fetch[5] == 0x600 && available == base_bytes) ||
                           (fetch[5] == 0x30E00 && base_bytes == 196608 && available == 393216)
                         : out.format == 19 ? fetch[5] == 0x60E00 && base_bytes == 393216 && available == 786432
                         : fetch[5] == 0x600 && out.width == 128 && available == base_bytes;  // CUBEMAP_2.
    const auto side = out.format == 20 ? 128u : 256u;
    if (cube && (out.width != side || out.height != side || pitch != side ||
                 !valid_cube ||
                 be32(payload.data()) != available)) fail("unexpected reflection cube");
    return out;
}

// Opens a gap of `count` bits at bit `at` and puts `value` there.
std::size_t insert_bits(std::size_t base, unsigned at, unsigned count, std::size_t value) {
    const std::size_t low = (std::size_t{1} << at) - 1;
    return (base & ~low) << count | value << at | (base & low);
}

// Byte offset of a block. Start from tile, y3..y1, x2..x0, byte and insert the remaining bits.
std::size_t tiled_offset(std::uint32_t x, std::uint32_t y, const Layout& layout) {
    const std::size_t tile = std::size_t{y / tile_blocks} * layout.tile_pitch + x / tile_blocks;
    std::size_t offset = (tile << 6 | (y & 14) << 2 | (x & 7)) << layout.block_log2;
    offset = insert_bits(offset, 4, 1, y & 1);
    offset = insert_bits(offset, 6, 2, ((x >> 3) + (y >> 2 & 2)) & 3);
    return insert_bits(offset, 11, 1, y >> 4 & 1);
}

// Each group covers 32x16 blocks in four consecutive Z slices. The bits inserted are
// those of the 2D case, with another bank. The padding slices of an R8 image are not
// subsequent rows of it.
std::size_t volume_offset(std::uint32_t x, std::uint32_t y, std::uint32_t z, const Layout& layout) {
    const auto row_groups = 2 * ((layout.rows + tile_blocks - 1) / tile_blocks);
    const std::size_t group = ((z / 4) * row_groups + y / 16) * layout.tile_pitch + x / tile_blocks;
    const std::uint32_t bank = ((y >> 3) ^ (z >> 2)) & 1;
    const std::uint32_t pipe = ((x >> 3) + 2 * bank) & 3;
    std::size_t offset = (group << 7 | (z & 3) << 5 | (y & 6) << 2 | (x & 7)) << layout.block_log2;
    offset = insert_bits(offset, 4, 1, y & 1);
    offset = insert_bits(offset, 6, 2, pipe);
    return insert_bits(offset, 11, 1, bank);
}

Texel rgb565(std::uint32_t c) {
    const std::uint32_t r = c >> 11, g = c >> 5 & 63, b = c & 31;
    return {static_cast<std::uint8_t>(r << 3 | r >> 2), static_cast<std::uint8_t>(g << 2 | g >> 4),
            static_cast<std::uint8_t>(b << 3 | b >> 2), 255};
}

Texel mix(const Texel& a, const Texel& b, std::uint32_t wa, std::uint32_t wb) {
    Texel out;
    for (std::size_t i = 0; i < 4; ++i)
        out[i] = static_cast<std::uint8_t>((a[i] * wa + b[i] * wb) / (wa + wb));
    return out;
}

void decode_block(const std::uint8_t* p, std::uint32_t format, std::array<Texel, 16>& out) {
    const std::uint8_t* color = format == 18 ? p : p + 8;
    const std::uint32_t c0 = be16(color), c1 = be16(color + 2);
    const std::uint32_t indices = be16(color + 4) | be16(color + 6) << 16;
    std::array<Texel, 4> palette{rgb565(c0), rgb565(c1)};
    // Only BC1 has the three-colour mode with transparent black.
    if (format != 18 || c0 > c1) {
        palette[2] = mix(palette[0], palette[1], 2, 1);
        palette[3] = mix(palette[0], palette[1], 1, 2);
    } else {
        palette[2] = mix(palette[0], palette[1], 1, 1);
        palette[3] = {};
    }
    for (std::uint32_t i = 0; i < 16; ++i) out[i] = palette[indices >> 2 * i & 3];

    if (format == 19) {
        for (std::uint32_t i = 0; i < 16; ++i)
            out[i][3] = static_cast<std::uint8_t>((be16(p + i / 4 * 2) >> i % 4 * 4 & 15) * 17);
    } else if (format == 20) {
        const std::uint32_t a0 = p[1], a1 = p[0];
        std::array<std::uint32_t, 8> alpha{a0, a1, 0, 0, 0, 0, 0, 255};
        const std::uint32_t steps = a0 > a1 ? 7 : 5;
        for (std::uint32_t i = 1; i < steps; ++i) alpha[i + 1] = ((steps - i) * a0 + i * a1) / steps;
        const std::uint64_t bits =
            be16(p + 2) | std::uint64_t{be16(p + 4)} << 16 | std::uint64_t{be16(p + 6)} << 32;
        for (std::uint32_t i = 0; i < 16; ++i)
            out[i][3] = static_cast<std::uint8_t>(alpha[bits >> 3 * i & 7]);
    }
}

// One 2D image: a whole texture, one face of a cube or slice `z` of a volume.
void decode_face(const Layout& layout, const std::uint8_t* texels, std::uint8_t* output,
                 std::uint32_t z) {
    std::array<Texel, 16> block;
    for (std::uint32_t row = 0; row < layout.rows; ++row) {
        for (std::uint32_t column = 0; column < layout.columns; ++column) {
            const std::uint8_t* source =
                texels + (layout.volume ? volume_offset(column, row, z, layout)
                                        : tiled_offset(column, row, layout));
            if (layout.format == 2)
                block[0] = {0, 0, 0, *source};
            else if (layout.format == 6)
                block[0] = {source[1], source[2], source[3], source[0]};  // Stored as ARGB.
            else
                decode_block(source, layout.format, block);
            const std::uint32_t x0 = column * layout.block_size, y0 = row * layout.block_size;
            const std::uint32_t copied = std::min(layout.block_size, layout.width - x0);
            for (std::uint32_t y = 0; y < std::min(layout.block_size, layout.height - y0); ++y) {
                const std::size_t target = (std::size_t{y0 + y} * layout.width + x0) * 4;
                std::memcpy(output + target, &block[y * 4], copied * sizeof(Texel));
            }
        }
    }
}

Image decode_layout(Bytes payload, const Layout& layout) {
    const auto* texels = payload.data() + header_size;
    const std::size_t stride = std::size_t{layout.width} * layout.height * 4;
    Image image{layout.width, layout.height, {}, layout.layers, layout.depth, layout.volume};
    image.rgba.resize(stride * layout.layers * layout.depth);
    for (std::uint32_t i = 0; i < layout.layers; ++i)
        for (std::uint32_t z = 0; z < layout.depth; ++z)
            decode_face(layout, texels + i * layout.layer_bytes,
                        image.rgba.data() + (i * layout.depth + z) * stride, z);
    return image;
}

}  // namespace

// Only the campaign loader admits the reflection cube and the Ryvius volumes.
Image decode_texture(std::span<const std::uint8_t> payload, bool allow_volume_and_cube) {
    return decode_layout(payload, read_layout(payload, allow_volume_and_cube));
}

Image decode_particle_texture(std::span<const std::uint8_t> payload) {
    return decode_layout(payload, read_layout(payload, false, true));
}

}  // namespace n3::vk_scene

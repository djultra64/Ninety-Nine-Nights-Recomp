// Copyright (c) 2026 djultra64
// SPDX-License-Identifier: BSD-3-Clause
// Standalone: clang++ -std=c++20 -I<SDK>/src vulkan_minimap_direct_test.cpp

#include <cstdio>

#include "gpu/xenos/vulkan/minimap_direct.h"

using namespace rex::gpu::vulkan::minimap;

static int failures = 0;
#define CHECK(x) \
  if (!(x)) std::printf("FAIL line %d: %s\n", __LINE__, #x), ++failures

// The resolves of the N3 trace: 256x256 from a 320 pixel surface to k_8_8_8_8, 8in32, red/blue swapped.
static Copy Traced(std::uint32_t address, std::uint32_t scale) {
  Copy c;
  c.scale_x = c.scale_y = scale;
  c.fill_half_pixel = scale > 1;
  c.surface_pitch_tiles = 4;
  c.width = c.height = 256;
  c.dest_pitch = 256;
  c.dest_format = 6;
  c.dest_endian = 2;
  c.swap_red_blue = true;
  c.base = c.extent_start = address;
  c.extent_length = 256 * 256 * 4;
  return c;
}

static Owner Whole() {
  Owner o;
  o.rectangles = 1;
  o.pitch_tiles = 4;
  o.rows = 16;
  o.row_last_end = 4;
  return o;
}

static Target Cached(std::uint32_t address, std::uint32_t scale) {
  Target t;
  t.base = address;
  t.size = 256 * 256 * 4;
  t.width = t.height = 256;
  t.depth = 1;
  t.pitch = 256;
  t.format = 6;
  t.endian = 2;
  t.two_dimensional = t.tiled = true;
  t.scaled = scale > 1;
  t.host_rgba8 = true;
  return t;
}

#define REJECTED_COPY(field, value) \
  {                                 \
    Copy c = Traced(0x105DC000, 3); \
    c.field = value;                \
    CHECK(!Accepts(c));             \
  }
#define REJECTED_OWNER(field, value)                  \
  {                                                   \
    Owner o = Whole();                                \
    o.field = value;                                  \
    CHECK(!Owns(Traced(0x105DC000, 3), o));           \
  }
#define REJECTED_TARGET(field, value)                 \
  {                                                   \
    Target t = Cached(0x105DC000, 3);                 \
    t.field = value;                                  \
    CHECK(!Matches(Traced(0x105DC000, 3), t));        \
  }

int main() {
  // Addresses are whatever the run allocates.
  for (std::uint32_t address : {0x105DC000u, 0x1059C000u, 0x11566000u}) {
    CHECK(Accepts(Traced(address, 1)));
    CHECK(Accepts(Traced(address, 3)));
    CHECK(Matches(Traced(address, 3), Cached(address, 3)));
  }
  CHECK(Owns(Traced(0x105DC000, 3), Whole()));
  CHECK(!Matches(Traced(0x105DC000, 3), Cached(0x1059C000, 3)));

  REJECTED_COPY(surface_pitch_tiles, 16);
  REJECTED_COPY(msaa, 1);
  REJECTED_COPY(source_format, 1);
  REJECTED_COPY(depth, true);
  REJECTED_COPY(converts, false);
  REJECTED_COPY(source_x, 8);
  REJECTED_COPY(source_y, 8);
  REJECTED_COPY(width, 128);
  REJECTED_COPY(height, 128);
  REJECTED_COPY(dest_pitch, 512);
  REJECTED_COPY(dest_offset, 8);
  REJECTED_COPY(dest_array, true);
  REJECTED_COPY(dest_format, 4);
  REJECTED_COPY(dest_number, 1);
  REJECTED_COPY(dest_exp_bias, 1);
  REJECTED_COPY(scale_x, 0);
  REJECTED_COPY(scale_y, 8);
  REJECTED_COPY(extent_start, 0x105DD000);  // The base is not written.
  REJECTED_COPY(extent_length, 4096);       // Only a part of the texture is written.
  REJECTED_COPY(base, 0);

  REJECTED_OWNER(rectangles, 2);
  REJECTED_OWNER(rectangles, 0);
  REJECTED_OWNER(depth, true);
  REJECTED_OWNER(format, 1);
  REJECTED_OWNER(msaa, 1);
  REJECTED_OWNER(pitch_tiles, 16);
  REJECTED_OWNER(base_tiles, 1440);
  REJECTED_OWNER(row_first, 1);
  REJECTED_OWNER(rows, 15);
  REJECTED_OWNER(row_first_start, 1);
  REJECTED_OWNER(row_last_end, 3);

  REJECTED_TARGET(width, 128);
  REJECTED_TARGET(height, 128);
  REJECTED_TARGET(depth, 2);
  REJECTED_TARGET(pitch, 512);
  REJECTED_TARGET(format, 4);
  REJECTED_TARGET(endian, 1);
  REJECTED_TARGET(mip_levels_above_base, 1);
  REJECTED_TARGET(two_dimensional, false);
  REJECTED_TARGET(tiled, false);
  REJECTED_TARGET(scaled, false);
  REJECTED_TARGET(signed_separate, true);
  REJECTED_TARGET(host_rgba8, false);
  REJECTED_TARGET(size, 512 * 1024);  // The resolve does not cover all of it.

  // Unscaled: one region, everything.
  Regions r = GetRegions(Traced(0x105DC000, 1));
  CHECK(r.count == 1);
  CHECK(r.region[0].source == (Rect{0, 0, 256, 256}));
  CHECK(r.region[0].target == (Rect{0, 0, 256, 256}));

  // Scale 3: the resolve shader repeats column 1 and row 1 into column 0 and row 0.
  r = GetRegions(Traced(0x105DC000, 3));
  CHECK(r.count == 4);
  CHECK(r.region[0].source == (Rect{1, 1, 768, 768}));
  CHECK(r.region[0].target == (Rect{1, 1, 768, 768}));
  CHECK(r.region[1].source == (Rect{1, 1, 2, 768}));
  CHECK(r.region[1].target == (Rect{0, 1, 1, 768}));
  CHECK(r.region[2].source == (Rect{1, 1, 768, 2}));
  CHECK(r.region[2].target == (Rect{1, 0, 768, 1}));
  CHECK(r.region[3].source == (Rect{1, 1, 2, 2}));
  CHECK(r.region[3].target == (Rect{0, 0, 1, 1}));

  // No fill requested, no fill.
  Copy plain = Traced(0x105DC000, 3);
  plain.fill_half_pixel = false;
  CHECK(GetRegions(plain).count == 1);

  if (!failures) std::printf("minimap_direct_test: ok\n");
  return failures != 0;
}

#include "gpu/xenos/vulkan/menu_direct.h"

#include <cstdlib>
#include <iostream>

namespace menu = rex::gpu::vulkan::menu;

void require(bool value, const char* message) {
  if (!value) {
    std::cerr << message << '\n';
    std::exit(1);
  }
}

int main() {
  // A 1280x720 N3 screen pass at 3x draw scale. An intermediate resolve
  // uses a different address even when the destination is also a texture.
  const menu::Copy copy{0x1F6D8000, 1280, 720, 40, 3, 3, true, true};
  const menu::Swap swap{0x1F6D8000, 0x1F6D8000, 1280, 720, 40, true};
  menu::Frame<unsigned> frame;
  frame.Resolved(17, copy);
  require(!frame.Take(swap), "a resolve must have a live draw in this frame");

  frame.Drew(17);
  frame.Resolved(17, copy);
  auto selected = frame.Take(swap);
  require(selected && selected->source == 17, "swap consumes its current color attachment");
  require(selected->width == 3840 && selected->height == 2160, "uses the source draw scale");
  require(selected->fill_x == 1 && selected->fill_y == 1, "preserve the scaled resolve edge fill");
  require(!selected->swap_red_blue, "copy and fetch channel swaps cancel");
  require(!frame.Take(swap), "a subsequent swap cannot reuse stale color");

  auto rgba = swap;
  rgba.fetch_swaps_red_blue = false;
  frame.Drew(17);
  frame.Resolved(17, copy);
  selected = frame.Take(rgba);
  require(selected && selected->swap_red_blue, "a single red-blue swap reaches output");

  frame.Drew(17);
  frame.Resolved(17, copy);
  auto other_fetch = swap;
  other_fetch.fetch_address -= 4096;
  require(!frame.Take(other_fetch), "the live source must match the actual swap fetch");

  frame.Drew(17);
  frame.Resolved(33, copy);
  require(!frame.Take(swap), "an offscreen owner cannot replace the drawn attachment");

  frame.Drew(17);
  frame.Resolved(17, copy);
  frame.Interrupted();
  require(!frame.Take(swap), "a subsequent draw, copy or invalidation disqualifies the source");

  auto cropped = swap;
  cropped.width = 1272;
  frame.Drew(17);
  frame.Resolved(17, copy);
  require(!frame.Take(cropped), "the whole swap extent must be established");
}

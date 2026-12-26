#pragma once

#include "settings/display_trial.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

namespace n3::recomp {

// The desktop the window will open on, in physical pixels.
struct WindowArea {
  int work_width = 0;   // usable desktop, without the taskbar
  int work_height = 0;
  int frame_side = 0;   // decorations outside the client area
  int frame_top = 0;    // title bar included
  int dpi = 96;
};

struct WindowSize {
  settings::Resolution pixels;   // client area on screen
  settings::Resolution logical;  // the same before a compositor scales it

  // What to ask SDL for. Wayland sizes windows in the compositor's units, and
  // Windows and X11 in pixels.
  settings::Resolution Request(bool compositor_units) const {
    return compositor_units ? logical : pixels;
  }
};

// The startup window for `output`, shrunk in 16:9 to fit `area`, or nothing when
// the user chose a size. An unknown area leaves the output size as it is.
// `user_set` tells whether the user gave the named SDK option.
std::optional<WindowSize> ChooseXenosWindowSize(
    settings::Resolution output, const std::function<bool(std::string_view)>& user_set,
    const std::optional<WindowArea>& area);

// Fit a floating 16:9 window inside the compositor's configured client size.
settings::Resolution FitXenosWindowToBounds(settings::Resolution requested,
                                           settings::Resolution configured);

// The calls of a desktop that the SDK offers no query for, such as SDL's.
struct DesktopDisplays {
  // In the order the SDK's monitor option counts them.
  std::function<std::vector<std::uint32_t>()> list;
  std::function<std::uint32_t()> primary;  // zero when unknown
  // The desktop without panels, in the units the SDK creates windows in.
  std::function<std::optional<settings::Resolution>(std::uint32_t)> usable;
  std::function<float(std::uint32_t)> content_scale;  // zero when unknown
  // Pixels per unit of `usable`: the scale of a Wayland desktop, 1 elsewhere.
  std::function<float(std::uint32_t)> pixel_density;  // zero when unknown
};

// The area of the monitor the SDK will open on, with the primary's scale.
// Decorations are unknown before the window exists. Nothing when the desktop does
// not answer.
std::optional<WindowArea> WindowAreaOnDisplays(const DesktopDisplays& displays, int monitor);

// Nothing on platforms without a query. `monitor` is the SDK option of that name.
std::optional<WindowArea> QueryWindowArea(int monitor);

}  // namespace n3::recomp

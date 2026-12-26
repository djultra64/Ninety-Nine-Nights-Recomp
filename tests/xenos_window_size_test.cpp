#include "recomp/xenos_window_size.h"

#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using n3::recomp::ChooseXenosWindowSize;
using n3::recomp::WindowArea;
using n3::settings::Resolution;

namespace {

void Check(bool result, const std::string& message) {
  if (!result) throw std::runtime_error(message);
}

bool Nothing(std::string_view) { return false; }

constexpr Resolution kModes[]{{1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160}};

// A 1920x1080 monitor at 100 % with a 48 px taskbar, and Windows 11 decorations.
constexpr WindowArea kFullHd{1920, 1032, 8, 31, 96};

void Expect(Resolution output, const WindowArea& area, Resolution pixels, Resolution logical,
            const std::string& name) {
  const auto size = ChooseXenosWindowSize(output, Nothing, area);
  Check(size && size->pixels == pixels && size->logical == logical, name);
}

void TestUserChoiceWins() {
  for (const std::string_view set : {"window_width", "window_height", "video_mode_width",
                                     "video_mode_height", "resolution"}) {
    const auto size = ChooseXenosWindowSize(
        kModes[1], [&](std::string_view name) { return name == set; }, kFullHd);
    Check(!size, "a user size wins: " + std::string(set));
  }
  const auto size = ChooseXenosWindowSize(
      kModes[0], [](std::string_view name) { return name == "fullscreen"; }, kFullHd);
  Check(size.has_value(), "other options do not decide the size");
}

void TestFit() {
  Expect({1280, 720}, kFullHd, {1280, 720}, {1280, 720}, "720p fits and keeps its size");
  // The title bar has to stay inside the work area while SDL centres the client
  // area in it, so the same margin is left above and below.
  for (const auto output : {kModes[1], kModes[2], kModes[3]}) {
    Expect(output, kFullHd, {1712, 963}, {1712, 963}, "a window larger than the desktop shrinks");
  }
  Expect({1920, 1080}, {1936, 1142, 8, 31, 96}, {1920, 1080}, {1920, 1080},
         "a window that just fits is left alone");
  Expect({1920, 1080}, {1000, 1000, 8, 31, 96}, {976, 549}, {976, 549},
         "a narrow desktop limits the width");
  Expect({1920, 1080}, {20, 20, 8, 31, 96}, {1920, 1080}, {1920, 1080},
         "an impossible desktop changes nothing");
}

void TestScaling() {
  // 150 % on 2560x1600: a Wayland compositor multiplies the logical size by 1.5.
  constexpr WindowArea scaled{2560, 1528, 12, 47, 144};
  Expect({1920, 1080}, scaled, {1920, 1080}, {1280, 720}, "1080p stays 1920x1080 pixels");
  Expect({3840, 2160}, scaled, {2528, 1422}, {1685, 948}, "4K shrinks in pixels, then scales");
  for (const int dpi : {96, 120, 144, 168, 192, 240, 288}) {
    for (const auto output : kModes) {
      const auto size = ChooseXenosWindowSize(output, Nothing, WindowArea{7680, 4320, 16, 64, dpi});
      Check(size && size->pixels == output, "large desktop at any scale");
      // Windows and X11 size a window in pixels; only a compositor scales it.
      Check(size->Request(false) == output, "a pixel desktop is asked for the chosen pixels");
      Check(size->Request(true) == size->logical, "a compositor is asked for its own units");
      // The compositor's conversion, at most rounding up.
      const auto sdk = [&](std::uint32_t logical) { return (logical * dpi + 95) / 96; };
      const auto width = sdk(size->logical.width);
      const auto height = sdk(size->logical.height);
      Check(width <= output.width && output.width - width <= dpi / 96u &&
                height <= output.height && output.height - height <= dpi / 96u,
            "the window never exceeds the chosen pixels at dpi " + std::to_string(dpi));
    }
  }
}

void TestCompositorBounds() {
  using n3::recomp::FitXenosWindowToBounds;
  // SDL reports the full output at 175%. KWin caps the client independently
  // of the desktop panel and its 28 logical pixel title bar.
  constexpr WindowArea wayland{2194, 1234, 0, 0, 96};
  const auto large = ChooseXenosWindowSize(kModes[3], Nothing, wayland);
  Check(large && large->logical == Resolution{2192, 1233}, "initial full display bounds");
  Check(FitXenosWindowToBounds(large->logical, {2192, 1156}) == Resolution{2048, 1152},
        "the clipped window keeps 16:9 without regaining the lost height");
  Check(FitXenosWindowToBounds(large->logical, {2194, 1234}) ==
            Resolution{2192, 1233},
        "the full bounds keep the initial 16:9");
  Check(FitXenosWindowToBounds(kModes[1], {2194, 1156}) == Resolution{1920, 1080},
        "the 1080p request already fits the compositor bounds");
  Check(FitXenosWindowToBounds(kModes[1], {1601, 1080}) == Resolution{1600, 900},
        "a clipped width limits both axes");
}

void TestUnknownDesktop() {
  const auto size = ChooseXenosWindowSize({1920, 1080}, Nothing, std::nullopt);
  Check(size && size->pixels == Resolution{1920, 1080} &&
            size->logical == Resolution{1920, 1080},
        "without a desktop query the output size is requested as it is");
}

// Two monitors: a small primary at 100 % and a large one at 150 %.
n3::recomp::DesktopDisplays Displays() {
  n3::recomp::DesktopDisplays displays;
  displays.list = [] { return std::vector<std::uint32_t>{11, 22}; };
  displays.primary = [] { return std::uint32_t{11}; };
  displays.usable = [](std::uint32_t id) -> std::optional<Resolution> {
    if (id == 11) return Resolution{1366, 728};
    if (id == 22) return Resolution{2560, 1528};
    return std::nullopt;
  };
  displays.content_scale = [](std::uint32_t id) { return id == 11 ? 1.0f : 1.5f; };
  return displays;
}

// Where the SDK has no query of its own (Linux), SDL's answers become the area.
void TestAreaOnDisplays() {
  using n3::recomp::WindowAreaOnDisplays;
  const auto is = [](const std::optional<WindowArea>& area, int width, int height, int dpi) {
    return area && area->work_width == width && area->work_height == height &&
           area->frame_side == 0 && area->frame_top == 0 && area->dpi == dpi;
  };
  auto displays = Displays();
  Check(is(WindowAreaOnDisplays(displays, 0), 1366, 728, 96), "the default is the primary monitor");
  Check(is(WindowAreaOnDisplays(displays, 2), 2560, 1528, 96),
        "a chosen monitor, at the primary's scale");
  Check(is(WindowAreaOnDisplays(displays, 3), 1366, 728, 96), "a missing monitor is the primary");
  Expect({1920, 1080}, *WindowAreaOnDisplays(displays, 0), {1280, 720}, {1280, 720},
         "a small desktop shrinks the window");

  displays.primary = [] { return std::uint32_t{22}; };
  Check(is(WindowAreaOnDisplays(displays, 0), 2560, 1528, 144), "150 % is 144 dpi");
  Expect({1920, 1080}, *WindowAreaOnDisplays(displays, 0), {1920, 1080}, {1280, 720},
         "a compositor multiplies the logical size by the scale");

  displays.content_scale = [](std::uint32_t) { return 0.0f; };
  Check(is(WindowAreaOnDisplays(displays, 0), 2560, 1528, 96), "an unknown scale is 100 %");

  // Wayland: a 3840x2160 monitor at 150 % is 2560x1440 units of content scale 1.
  displays.usable = [](std::uint32_t) -> std::optional<Resolution> { return Resolution{2560, 1440}; };
  displays.content_scale = [](std::uint32_t) { return 1.0f; };
  displays.pixel_density = [](std::uint32_t) { return 1.5f; };
  Check(is(WindowAreaOnDisplays(displays, 0), 3840, 2160, 144), "Wayland's scale is its density");
  Expect({1920, 1080}, *WindowAreaOnDisplays(displays, 0), {1920, 1080}, {1280, 720},
         "a scaled Wayland desktop still gets the chosen pixels");
  displays.pixel_density = [](std::uint32_t) { return 0.0f; };
  Check(is(WindowAreaOnDisplays(displays, 0), 2560, 1440, 96), "an unknown density is 1");

  displays.usable = [](std::uint32_t) -> std::optional<Resolution> { return std::nullopt; };
  Check(!WindowAreaOnDisplays(displays, 0), "no usable bounds, no area");
  displays.usable = [](std::uint32_t) -> std::optional<Resolution> { return Resolution{0, 700}; };
  Check(!WindowAreaOnDisplays(displays, 0), "an empty area is unknown");
  displays = Displays();
  displays.primary = [] { return std::uint32_t{0}; };
  Check(!WindowAreaOnDisplays(displays, 0), "no monitor, no area");
}

void TestDesktopQuery() {
#ifdef _WIN32
  for (const int monitor : {0, 1}) {
    const auto area = n3::recomp::QueryWindowArea(monitor);
    Check(area && area->work_width > 0 && area->work_height > 0 && area->dpi >= 96 &&
              area->frame_side >= 0 && area->frame_top > area->frame_side,
          "Windows reports a work area, a scale and a title bar");
  }
#else
  Check(!n3::recomp::QueryWindowArea(0), "no desktop query outside Windows");
#endif
}

}  // namespace

int main() {
  try {
    TestUserChoiceWins();
    TestFit();
    TestScaling();
    TestCompositorBounds();
    TestUnknownDesktop();
    TestAreaOnDisplays();
    TestDesktopQuery();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
  return 0;
}

#include "recomp/xenos_window_size.h"

#include <algorithm>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <shellscalingapi.h>
#pragma comment(lib, "shcore")
#pragma comment(lib, "user32")
#endif

namespace n3::recomp {

std::optional<WindowSize> ChooseXenosWindowSize(
    settings::Resolution output, const std::function<bool(std::string_view)>& user_set,
    const std::optional<WindowArea>& area) {
  // The SDK sizes its window from any of these.
  for (const std::string_view name : {"window_width", "window_height", "video_mode_width",
                                      "video_mode_height", "resolution"}) {
    if (user_set(name)) return std::nullopt;
  }

  auto pixels = output;
  const int dpi = area ? area->dpi : 96;
  if (area) {
    // SDL centres the client area in the work area, so the room the title bar
    // needs above it is also left below.
    const int width = area->work_width - 2 * area->frame_side;
    const int height = area->work_height - 2 * area->frame_top;
    if (std::cmp_greater(output.width, width) || std::cmp_greater(output.height, height)) {
      if (width > 0 && height > 0) {
        pixels = FitXenosWindowToBounds(
            output, {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)});
      }
    }
  }

  // A compositor multiplies by dpi / 96: round down, not past the chosen size.
  return WindowSize{pixels, {pixels.width * 96 / dpi, pixels.height * 96 / dpi}};
}

settings::Resolution FitXenosWindowToBounds(settings::Resolution requested,
                                           settings::Resolution configured) {
  const auto step = std::min(std::min(requested.width, configured.width) / 16,
                             std::min(requested.height, configured.height) / 9);
  return step ? settings::Resolution{step * 16, step * 9} : requested;
}

std::optional<WindowArea> WindowAreaOnDisplays(const DesktopDisplays& displays, int monitor) {
  const auto primary = displays.primary();
  auto chosen = primary;
  if (monitor > 0) {
    const auto all = displays.list();
    if (std::cmp_less_equal(monitor, all.size())) chosen = all[monitor - 1];
  }
  if (!chosen) return std::nullopt;
  const auto usable = displays.usable(chosen);
  if (!usable || !usable->width || !usable->height) return std::nullopt;
  const auto or_one = [](float value) { return value > 0.0f ? value : 1.0f; };
  const auto density = [&](std::uint32_t id) {
    return or_one(displays.pixel_density ? displays.pixel_density(id) : 0.0f);
  };
  WindowArea area;
  area.work_width = static_cast<int>(usable->width * density(chosen) + 0.5f);
  area.work_height = static_cast<int>(usable->height * density(chosen) + 0.5f);
  // The scale as a DPI. Wayland reports it as density, X11 as content scale.
  const float scale = or_one(displays.content_scale(primary)) * density(primary);
  area.dpi = static_cast<int>(scale * 96.0f + 0.5f);
  return area;
}

#ifdef _WIN32
namespace {

BOOL CALLBACK ShrinkToMonitor(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
  auto& area = *reinterpret_cast<WindowArea*>(data);
  MONITORINFO info{sizeof(info)};
  if (!GetMonitorInfoW(monitor, &info)) return TRUE;
  const int width = info.rcWork.right - info.rcWork.left;
  const int height = info.rcWork.bottom - info.rcWork.top;
  if (!area.work_width || width < area.work_width) area.work_width = width;
  if (!area.work_height || height < area.work_height) area.work_height = height;
  return TRUE;
}

}  // namespace

std::optional<WindowArea> QueryWindowArea(int monitor) {
  const auto primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  WindowArea area;
  // SDL numbers monitors its own way, so a chosen one gets the smallest of all.
  if (monitor > 0) {
    EnumDisplayMonitors(nullptr, nullptr, ShrinkToMonitor, reinterpret_cast<LPARAM>(&area));
  } else {
    ShrinkToMonitor(primary, nullptr, nullptr, reinterpret_cast<LPARAM>(&area));
  }
  if (!area.work_width || !area.work_height) return std::nullopt;

  // The decorations are measured at the primary monitor's scale.
  UINT dpi = 96, dpi_y = 96;
  if (FAILED(GetDpiForMonitor(primary, MDT_EFFECTIVE_DPI, &dpi, &dpi_y))) dpi = 96;
  area.dpi = static_cast<int>(dpi);

  // The style SDL gives a resizable window.
  RECT frame{};
  if (!AdjustWindowRectExForDpi(&frame, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi)) return std::nullopt;
  area.frame_side = frame.right;
  area.frame_top = -frame.top;
  return area;
}
#else
std::optional<WindowArea> QueryWindowArea(int) { return std::nullopt; }
#endif

}  // namespace n3::recomp

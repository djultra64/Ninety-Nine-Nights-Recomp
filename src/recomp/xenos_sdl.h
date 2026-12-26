#pragma once

// The SDL calls of the Xenos host, for the platforms where the SDK offers no
// equivalent. They reach the SDL3 the SDK's own UI driver uses, a shared library.

#include "recomp/xenos_window_size.h"

#include <rex/logging/log_category.h>

#include <SDL3/SDL_error.h>
#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_messagebox.h>
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_video.h>

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace n3::recomp {

// Only on the UI thread, once the SDK has started SDL's video.
inline std::optional<WindowArea> QuerySdlWindowArea(int monitor) {
  DesktopDisplays displays;
  displays.list = [] {
    std::vector<std::uint32_t> ids;
    int count = 0;
    if (SDL_DisplayID* all = SDL_GetDisplays(&count)) {
      ids.assign(all, all + count);
      SDL_free(all);
    }
    return ids;
  };
  displays.primary = [] { return std::uint32_t{SDL_GetPrimaryDisplay()}; };
  displays.usable = [](std::uint32_t id) -> std::optional<settings::Resolution> {
    SDL_Rect bounds{};
    if (!SDL_GetDisplayUsableBounds(id, &bounds) || bounds.w <= 0 || bounds.h <= 0)
      return std::nullopt;
    return settings::Resolution{static_cast<std::uint32_t>(bounds.w),
                                static_cast<std::uint32_t>(bounds.h)};
  };
  displays.content_scale = [](std::uint32_t id) { return SDL_GetDisplayContentScale(id); };
  displays.pixel_density = [](std::uint32_t id) {
    const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(id);
    return mode ? mode->pixel_density : 0.0f;
  };
  return WindowAreaOnDisplays(displays, monitor);
}

inline bool UsesWaylandVideo() {
  const char* driver = SDL_GetCurrentVideoDriver();
  return driver && std::string_view(driver) == "wayland";
}

// Call on the UI thread after opening the window or asking SDL to leave fullscreen.
inline void FitWaylandWindow(settings::Resolution requested) {
  if (!UsesWaylandVideo()) return;
  int count = 0;
  SDL_Window** windows = SDL_GetWindows(&count);
  SDL_Window* window = count == 1 ? windows[0] : nullptr;
  SDL_free(windows);
  if (!window || !SDL_SyncWindow(window) ||
      (SDL_GetWindowFlags(window) & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MAXIMIZED |
                                    SDL_WINDOW_MINIMIZED))) return;
  int width = 0;
  int height = 0;
  if (!SDL_GetWindowSize(window, &width, &height) || width <= 0 || height <= 0) return;
  // SDL has already applied the compositor's client limits (including the
  // room it reserves for decorations). Correct the per-axis clipping.
  const settings::Resolution configured{static_cast<std::uint32_t>(width),
                                         static_cast<std::uint32_t>(height)};
  const auto fit = FitXenosWindowToBounds(requested, configured);
  if (fit != configured) SDL_SetWindowSize(window, fit.width, fit.height);
}

inline bool HasDisplayEnvironment(const char* name) {
  const char* value = std::getenv(name);
  return value && *value;
}

// The SDK's own message box only prints on Linux.
inline void ShowSdlError(const std::string& message) {
  const char* driver = SDL_GetCurrentVideoDriver();
  const bool has_x11 = HasDisplayEnvironment("DISPLAY");
  const bool wayland = UsesWaylandVideo();
  if (wayland || (!driver && (HasDisplayEnvironment("WAYLAND_DISPLAY") || has_x11))) {
    const auto show = [](const char* const* arguments) {
      SDL_Process* dialog = SDL_CreateProcess(arguments, false);
      if (!dialog) return false;
      int exit_code = -1;
      const bool shown = SDL_WaitProcess(dialog, true, &exit_code) && exit_code == 0;
      SDL_DestroyProcess(dialog);
      return shown;
    };
    const char* kde[] = {"kdialog", "--title", "n3_recomp", "--error", message.c_str(), nullptr};
    if (show(kde)) return;
    const char* gtk[] = {"zenity", "--error", "--no-markup", "--title", "n3_recomp",
                        "--text", message.c_str(), nullptr};
    if (show(gtk)) return;
  }
  // SDL can fall through to its X11 dialog, which needs a display.
  if (!has_x11) return;
  // On startup failure the selected driver may be unavailable. Use SDL's X11
  // message box directly when there is no active X11 video driver.
  if (!driver || wayland)
    SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "x11", SDL_HINT_OVERRIDE);
  SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "n3_recomp", message.c_str(), nullptr);
}

}  // namespace n3::recomp

#pragma once

#include <atomic>
#include <cstdint>
#include <optional>

namespace n3::recomp {

enum class ResolutionDirection { Previous, Next };

// Only this experimental row and the two observed directional events are
// handled. Everything else must continue through the game's original handler.
std::optional<ResolutionDirection> DecodeResolutionEvent(std::uint32_t control,
                                                        std::uint32_t subtype);

// The Video page has resolution, anti-aliasing, display mode, VSync, the
// anisotropic filter, draw distance. Language and the entry to Video are on the first page.
inline constexpr std::uint32_t kResolutionButton = 0x03901008;
inline constexpr std::uint32_t kAntiAliasingButton = 0x03901009;
inline constexpr std::uint32_t kDisplayModeButton = 0x0390100A;
inline constexpr std::uint32_t kLanguageButton = 0x0390100B;
// Navigation: it opens the Video page and holds no value.
inline constexpr std::uint32_t kVideoButton = 0x0390100C;
inline constexpr std::uint32_t kVSyncButton = 0x0390100D;
inline constexpr std::uint32_t kAnisotropicButton = 0x0390100E;
inline constexpr std::uint32_t kDrawDistanceButton = 0x0390100F;
enum class VideoRow { Resolution, AntiAliasing, DisplayMode, Language, VSync, Anisotropic, DrawDistance };
struct VideoEvent {
  VideoRow row;
  ResolutionDirection direction;
};
// The row whose button has this ID.
std::optional<VideoRow> VideoRowOf(std::uint32_t control);
std::optional<VideoEvent> DecodeVideoEvent(std::uint32_t control, std::uint32_t subtype);

// The player's draw distance in effect, as a factor of the game's own: 1, 1.5
// or 2. The options publish it when the profile loads and on every accepted
// change; the renderer may read it from any thread, for instance once a frame.
inline std::atomic<float> published_draw_distance{1.0f};
inline float DrawDistanceScale() {
  return published_draw_distance.load(std::memory_order_relaxed);
}

}  // namespace n3::recomp

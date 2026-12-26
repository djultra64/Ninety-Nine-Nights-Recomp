#pragma once

#include <cstdint>
#include <optional>

namespace n3::recomp {

enum class ResolutionDirection { Previous, Next };

// Only this experimental row and the two observed directional events are
// handled. Everything else must continue through the game's original handler.
std::optional<ResolutionDirection> DecodeResolutionEvent(std::uint32_t control,
                                                        std::uint32_t subtype);

// The Video page has resolution, anti-aliasing, display mode, VSync and the
// anisotropic filter. Language and the entry to Video are on the first page.
inline constexpr std::uint32_t kResolutionButton = 0x03901008;
inline constexpr std::uint32_t kAntiAliasingButton = 0x03901009;
inline constexpr std::uint32_t kDisplayModeButton = 0x0390100A;
inline constexpr std::uint32_t kLanguageButton = 0x0390100B;
// Navigation: it opens the Video page and holds no value.
inline constexpr std::uint32_t kVideoButton = 0x0390100C;
inline constexpr std::uint32_t kVSyncButton = 0x0390100D;
inline constexpr std::uint32_t kAnisotropicButton = 0x0390100E;
enum class VideoRow { Resolution, AntiAliasing, DisplayMode, Language, VSync, Anisotropic };
struct VideoEvent {
  VideoRow row;
  ResolutionDirection direction;
};
// The row whose button has this ID.
std::optional<VideoRow> VideoRowOf(std::uint32_t control);
std::optional<VideoEvent> DecodeVideoEvent(std::uint32_t control, std::uint32_t subtype);

}  // namespace n3::recomp

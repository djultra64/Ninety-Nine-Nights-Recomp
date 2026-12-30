#include "recomp/native_option_event.h"

namespace n3::recomp {
namespace {

std::optional<ResolutionDirection> Arrow(std::uint32_t subtype) {
  if (subtype == 8) return ResolutionDirection::Previous;
  if (subtype == 9) return ResolutionDirection::Next;
  return std::nullopt;
}

}  // namespace

std::optional<ResolutionDirection> DecodeResolutionEvent(std::uint32_t control,
                                                        std::uint32_t subtype) {
  if (control != kResolutionButton) return std::nullopt;
  return Arrow(subtype);
}

std::optional<VideoRow> VideoRowOf(std::uint32_t control) {
  switch (control) {
    case kResolutionButton:
      return VideoRow::Resolution;
    case kAntiAliasingButton:
      return VideoRow::AntiAliasing;
    case kDisplayModeButton:
      return VideoRow::DisplayMode;
    case kLanguageButton:
      return VideoRow::Language;
    case kVSyncButton:
      return VideoRow::VSync;
    case kAnisotropicButton:
      return VideoRow::Anisotropic;
    case kDrawDistanceButton:
      return VideoRow::DrawDistance;
    default:
      return std::nullopt;
  }
}

std::optional<VideoEvent> DecodeVideoEvent(std::uint32_t control, std::uint32_t subtype) {
  const auto direction = Arrow(subtype);
  const auto row = VideoRowOf(control);
  if (!direction || !row) return std::nullopt;
  return VideoEvent{*row, *direction};
}

}  // namespace n3::recomp

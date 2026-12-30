#pragma once

#include "settings/restart_resolution.h"

#include <filesystem>
#include <optional>
#include <vector>

namespace n3::settings {

// Saved with the resolution. 4K has no supersampled step, so it never holds Ssaa.
enum class AntiAliasing { Off, Fxaa, Ssaa };

enum class DisplayMode { Fullscreen, Windowed };

enum class Language { English, German, French, Spanish, Italian };

enum class Anisotropic { Off, X2, X4, X8, X16 };

enum class DrawDistance { X1, X1_5, X2 };

enum class MinimapSize { X100, X125, X150 };

struct StableRead {
  JournalStatus status;
  std::optional<Resolution> resolution;
  AntiAliasing aa = AntiAliasing::Off;
  DisplayMode display_mode = DisplayMode::Fullscreen;
  Language language = Language::English;
  bool vsync = true;
  Anisotropic anisotropic = Anisotropic::X4;
  DrawDistance draw_distance = DrawDistance::X1;
  MinimapSize minimap_size = MinimapSize::X100;
};

// Owns only resolution.stable and resolution.pending in a caller-selected
// profile directory. The caller serializes access to the profile and supplies
// actual display capabilities.
class FileRestartJournal final : public RestartJournal {
 public:
  FileRestartJournal(std::filesystem::path directory, std::vector<Resolution> supported);
  JournalRead Load() override;
  StableRead LoadStable();
  bool Write(const ResolutionPending& value) override;
  // The restart trial and older writers keep choices they don't specify.
  bool SaveStable(Resolution value) override;
  bool SaveStableVideo(Resolution output, AntiAliasing aa);
  bool SaveStableVideo(Resolution output, AntiAliasing aa, DisplayMode mode);
  // Replaces the entire record in one write.
  bool SaveStableVideo(Resolution output, AntiAliasing aa, DisplayMode mode,
                       Language language, bool vsync, Anisotropic anisotropic,
                       DrawDistance draw_distance = DrawDistance::X1,
                       MinimapSize minimap_size = MinimapSize::X100);
  bool Clear() override;
  bool Supports(Resolution value) const override;

 private:
  std::filesystem::path directory_;
  std::vector<Resolution> supported_;
};

}  // namespace n3::settings

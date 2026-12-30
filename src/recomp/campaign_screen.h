#pragma once

// The window that prepares the Vulkan campaign before the game starts. It lives
// alone, ahead of the SDK's window and of any graphics driver.

#include "recomp/campaign_preparer.h"
#include "settings/file_restart_journal.h"

#include <functional>
#include <string_view>

struct SDL_Surface;

namespace n3::recomp {

struct CampaignScreen {
  settings::Language language = settings::Language::English;
  bool fullscreen = true;
  std::function<bool()> closing;  // the program was asked to end
  std::function<void(std::string_view)> log;
};

enum class CampaignScreenEnd { Ready, Left, NoWindow };
// Prepares the campaign of `setup` and shows how far it is, or why it failed and
// what to do. Ready only with a whole campaign. On the main thread.
CampaignScreenEnd ShowCampaignScreen(const CampaignSetup& setup, const CampaignScreen& screen);

// One picture of it, for the tests: `done` maps, or a failure.
struct CampaignPicture {
  int done = 0;
  CampaignFault fault = CampaignFault::None;
  bool asked_to_leave = false;
  bool operator==(const CampaignPicture&) const = default;
};
// Lays the text out with ImGui, which rexbase already has with its font, and fills
// the pixels itself: the SDK builds SDL without its renderers.
class CampaignPainter {
 public:
  explicit CampaignPainter(const std::filesystem::path& data = {});
  ~CampaignPainter();
  CampaignPainter(const CampaignPainter&) = delete;
  CampaignPainter& operator=(const CampaignPainter&) = delete;
  // `target` has the format SDL_PIXELFORMAT_RGBA32.
  void Paint(SDL_Surface& target, const CampaignPicture& picture, settings::Language language);

 private:
  void* context_;
  void* previous_;
  SDL_Surface* panorama_ = nullptr;
};

}  // namespace n3::recomp

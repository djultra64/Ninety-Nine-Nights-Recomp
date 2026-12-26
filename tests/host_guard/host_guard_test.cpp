// Runs the start-up checks of templates/rexglue-host/main.cpp.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include <rex/app/title_app.h>

#include "frame_rate_hooks.h"

std::unique_ptr<rex::app::TitleApp> MakeHostApp();

#define CHECK(condition) \
  do { if (!(condition)) { \
    std::fprintf(stderr, "FAILED: %s at line %d\n", #condition, __LINE__); \
    return 1; \
  } } while (false)

namespace {
int title_state_resets = 0;
}  // namespace

// Stands in for the frame hooks' own.
void n3::recomp::ResetTitleState() { ++title_state_resets; }

namespace {

// The host refused, said why, and nothing was mounted.
bool Refused(rex::app::TitleApp& app, const char* why) {
  const auto source = app.Mount();
  if (source) return false;
  if (source.error().message.find(why) == std::string::npos) {
    std::fprintf(stderr, "refused with: %s\n", source.error().message.c_str());
    return false;
  }
  return app.sdk_sources == 0;
}

}  // namespace

int main() {
#ifdef N3_UNHOOKED
  // Without the strong definitions the map keeps the originals.
  auto app = MakeHostApp();
  CHECK(Refused(*app, "hook"));
#else
  const auto directory = std::filesystem::temp_directory_path() /
      ("n3-host-guard-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  CHECK(std::filesystem::create_directory(directory));
  { std::ofstream(directory / "default.xex") << "not the supported executable"; }

  // An empty root is the SDK's to report: this shows the check can pass.
  auto app = MakeHostApp();
  CHECK(app->Mount().has_value());
  CHECK(app->sdk_sources == 1);

  app = MakeHostApp();
  app->GetTitleRuntime().paths.game_root.value = directory;
  CHECK(Refused(*app, "SHA-256"));

  app->GetTitleRuntime().paths.entry.value = "other.xex";
  CHECK(Refused(*app, "title.entry"));
  app->GetTitleRuntime().paths.entry.value = "default.xex";

  app->GetTitleRuntime().paths.game_vfs_overlay.value = directory / "overlay";
  CHECK(Refused(*app, "title.game_vfs_overlay"));

  // The host's graphics backend is the title's choice, so the command line and the
  // environment, which are higher layers, still win over it.
  rex::SettingsRegistry settings;
  CHECK(app->Configure(settings).has_value());
  CHECK((settings.values["gpu.driver"] ==
         std::map<rex::SettingLayer, std::string>{{rex::SettingLayer::kTitle, "vulkan"}}));

  // The game ending closes the program, without asking whether to restart it.
  using rex::kernel::TitleExitReason;
  for (const auto [reason, code] :
       {std::pair{TitleExitReason::kNormalExit, 0}, std::pair{TitleExitReason::kHardExit, 0},
        std::pair{TitleExitReason::kTitleDataError, 1}, std::pair{TitleExitReason::kBugCheck, 1}}) {
    rex::app::requested_exit = -1;
    app->EndTitle(reason);
    CHECK(rex::app::requested_exit == code);
  }
  CHECK(app->prompts == 0);
  // What the hooks remember of the title goes with it.
  CHECK(title_state_resets == 0);
  app->UnloadTitle();
  CHECK(title_state_resets == 1);
  std::filesystem::remove_all(directory);
#endif
}

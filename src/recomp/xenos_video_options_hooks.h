#pragma once

// The SDK's side of the game's own Video page: the saved choices reach the
// SDK's settings before it uses them, accepted ones while the game runs, and the
// guest hooks of the options screen drive the page. The portable side is
// xenos_video_options.h.

#include "recomp/xenos_video_options.h"

#include <rex/cli.h>
#include <rex/settings_registry.h>

#include <filesystem>
#include <optional>
#include <string>

namespace rex::ui {
class IUISystem;
}  // namespace rex::ui

namespace n3::recomp {

// Why the profile folder could not be opened.
struct ProfileFailure {
  std::string message;
  bool in_use = false;  // Another copy of the game has it.
};

// Before the SDK applies the command line: locks the profile, reads its record
// and writes each saved choice to its setting, unless the command line holds it.
// A saved choice governs over the environment.
std::optional<ProfileFailure> SettleXenosChoices(rex::SettingsRegistry& settings,
                                                 const rex::CLIArgList& line,
                                                 rex::ui::IUISystem& ui,
                                                 const std::filesystem::path& profile);

// With the UI running and before the game draws: sizes the window for the
// saved output, unless the player chose a size.
void SizeXenosWindow(rex::SettingsRegistry& settings, const rex::CLIArgList& line,
                     rex::ui::IUISystem& ui);

// The choices the game's own Video page shows and edits: of this process, for
// the guest hooks and the tests.
XenosVideoOptions& XenosPlayerVideoOptions();

// Asks for a display mode from any thread. False when it could not be queued.
bool RequestXenosDisplayMode(settings::DisplayMode mode);
// Before the window goes away: what is still queued does nothing.
void CloseXenosVideoOptions();

}  // namespace n3::recomp

#pragma once

// What the player's program adds to the SDK's application: it takes the game
// from beside itself, starts without arguments or files to edit, refuses what it
// must not do before anything is written, and says why.

#include "frame_rate_hooks.h"
#include "frame_rate_policy.h"
#include "recomp/player_paths.h"
#include "recomp/xenos_sdl.h"
#include "recomp/xenos_video_options.h"
#include "recomp/xenos_video_options_hooks.h"
#include "xex_guard.h"
#ifdef N3_VULKAN_MISSION_LIVE
#include "recomp/campaign_start.h"
#endif

#include <rex/app/app.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/platform/process.h>
#include <rex/settings_registry.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace n3::recomp {

// A native notice, since there may be no window yet. N3_NO_DIALOGS=1 leaves
// only the log and the console, for tests.
inline void ShowStartupError(std::string_view message) {
  const std::string text(message);
  REXLOG_ERROR("{}", text);
  std::fprintf(stderr, "%s\n", text.c_str());
  std::fflush(stderr);
  if (rex::platform::GetEnvironmentValue("N3_NO_DIALOGS") == "1") return;
#ifdef _WIN32
  const auto wide = std::filesystem::path(std::u8string(text.begin(), text.end())).wstring();
  MessageBoxW(nullptr, wide.c_str(), L"n3_recomp",
              MB_OK | MB_ICONERROR | MB_SETFOREGROUND | MB_TOPMOST);
#else
  ShowSdlError(text);
#endif
}

inline std::filesystem::path PathFromUtf8(std::string_view text) {
  return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

// The last value the command line gives the option, by any of its names. The later
// names are the ones RC2 took.
inline std::filesystem::path ChosenOnCommandLine(const rex::CLIArgList& line,
                                                 std::initializer_list<std::string_view> names) {
  std::filesystem::path chosen;
  for (const auto& option : line.GetOptions()) {
    if (std::ranges::find(names, std::string_view(option.name)) == names.end()) continue;
    if (option.value && !option.value->empty()) chosen = PathFromUtf8(*option.value);
  }
  return chosen;
}

inline PlayerPathChoices ChosenPlayerPaths(const rex::CLIArgList& line) {
  PlayerPathChoices chosen;
  chosen.game = ChosenOnCommandLine(line, {"title.game_root", "game_data_root"});
  chosen.app = ChosenOnCommandLine(line, {"app.root"});
  chosen.user = ChosenOnCommandLine(line, {"app.user_root", "user_data_root"});
  chosen.cache = ChosenOnCommandLine(line, {"app.cache_root", "cache_root"});
  chosen.logs = ChosenOnCommandLine(line, {"app.log_root"});
  return chosen;
}

// Every place the SDK would write, or read the game from, is fixed here: no
// environment variable, config file or later option moves it. The SDK reads no
// config file and writes none.
inline rex::Result<void> LockPlayerPaths(rex::SettingsRegistry& settings, const PlayerPaths& paths,
                                         const std::filesystem::path& log_file) {
  const std::pair<std::string_view, std::string> locked[] = {
      {"app.config_file", std::string()},
      {"app.root", Utf8Path(paths.app)},
      {"app.user_root", Utf8Path(paths.user)},
      {"app.cache_root", Utf8Path(paths.cache)},
      {"app.log_root", Utf8Path(paths.logs)},
      {"log.file_name", Utf8Path(log_file)},
      {"title.game_root", Utf8Path(paths.game)},
      {"title.game_writable", "false"},
  };
  for (const auto& [name, value] : locked) {
    if (auto set = settings.SetText(rex::SettingLayer::kLock, name, value); !set) return set;
  }
  return rex::Ok();
}

// The player sees the game alone: none of the SDK's panels answers a key, and no
// toast covers the picture. Achievements are still recorded. The toast setting is
// of the pinned SDK patch.
inline rex::Result<void> LockSdkPanels(rex::SettingsRegistry& settings) {
  const std::pair<std::string_view, std::string_view> locked[] = {
      {"ui.bind.debug", ""},
      {"ui.bind.console", ""},
      {"ui.bind.settings", ""},
      {"ui.bind.achievements", ""},
      {"ui.achievement_notifications", "false"},
  };
  for (const auto& [name, value] : locked) {
    if (auto set = settings.SetText(rex::SettingLayer::kLock, name, value); !set) return set;
  }
  return rex::Ok();
}

// What has to be in the environment before the graphics drivers start.
inline void ConfigurePlayerEnvironment([[maybe_unused]] const PlayerPaths& paths) {
#ifdef __linux__
  // Mesa's shader cache stays with the game's, unless the player moved it.
  setenv("MESA_SHADER_CACHE_DIR", paths.cache.c_str(), 0);
  // Steam gives its controller, the only one a Steam Deck has, to the game it sees
  // in front, and it sees X11 windows alone, on a desktop and in its Game Mode.
  const auto steam = rex::platform::GetEnvironmentValue("SteamGameId");
  const bool from_steam = steam && !steam->empty() && *steam != "0";
  const auto session = rex::platform::GetEnvironmentValue("XDG_SESSION_TYPE");
  // SDL_VIDEO_DRIVER, SDL_VIDEODRIVER and ui.sdl.video_driver take priority.
  if (from_steam)
    SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "x11,wayland", SDL_HINT_DEFAULT);
  else if (session == "wayland")
    SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "wayland,x11", SDL_HINT_DEFAULT);
#endif
}

// The game keeps its 40 updates/s: the measurement option of the development
// host, which an old launch option may still carry, does not reach the player's.
// Both are set before the guest runs: the hooks read their mode once.
inline rex::Result<void> LockPlayerPacing(rex::SettingsRegistry& settings,
                                          const rex::CLIArgList& line) {
  n3::player_host_pacing.store(true);
  if (auto registered = settings.Register(FrameRateSettings()); !registered) return registered;
  if (const auto asked = line.Get("n3.frame_rate"); asked && *asked != "original") {
    REXLOG_WARN("N3 player build ignores --n3.frame_rate={}: the game keeps its original pacing",
                *asked);
  }
  if (auto set = settings.SetText(rex::SettingLayer::kLock, "n3.frame_rate", "original"); !set)
    return set;
  // The guest's vertical blank, part of the same timing: at the refresh rate of
  // the guest's screen, and that at the SDK's 60 Hz. The VSync row of the game's
  // menu only permits tearing and leaves these alone.
  const std::pair<std::string_view, std::string_view> blank[] = {
      {"gpu.vsync", "true"},
      {"gpu.vblank_rate", "0"},
      {"ui.video_mode_refresh_rate", "60"},
  };
  for (const auto& [name, value] : blank) {
    if (auto set = settings.SetText(rex::SettingLayer::kLock, name, value); !set) return set;
  }
  return rex::Ok();
}

// Another copy of the game has the profile: the exit code of EX_TEMPFAIL, which
// the SDK uses for its own single instance lock.
inline constexpr int kInstanceHeldExitCode = 75;

template <typename Base>
class XenosPlayerApp : public Base {
 public:
  using Base::Base;

 protected:
  // The XEX this build was made for.
  std::string_view supported_xex = n3::kSupportedXexSha256;

  const PlayerPaths& player_paths() const { return player_paths_; }

  // Runs before the SDK creates a folder, a lock or the log.
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    const auto launcher = rex::platform::GetEnvironmentValue("RECOMPLAUNCHER_DATA");
    const auto& line = this->GetCommandLine();
    const auto paths =
        ResolvePlayerPaths(rex::platform::GetExecutableFolder(),
                           PathFromUtf8(launcher.value_or("")), ChosenPlayerPaths(line));
    const auto log_file = ChosenOnCommandLine(line, {"log.file_name", "log_file"});
    if (auto refused = CheckPlayerWritePaths(paths, log_file)) return Refuse(std::move(*refused));
    std::string error;
    if (!CheckXenosGameRoot(paths.game, supported_xex, error)) return Refuse(std::move(error));
    player_paths_ = paths;
    // Kept until the log opens, which needs the paths below.
    REXLOG_INFO("N3 game folder: {}", Utf8Path(paths.game));
    REXLOG_INFO("N3 data folder: {}", Utf8Path(paths.user));
    if (auto locked = LockPlayerPaths(settings, paths, log_file); !locked) return locked;
    if (auto locked = LockPlayerPacing(settings, line); !locked) return locked;
    if (auto locked = LockSdkPanels(settings); !locked) return locked;
    // The profile is locked here, before the SDK opens the log or a window.
    if (auto failed = SettleXenosChoices(settings, line, this->GetUI(), paths.user)) {
      if (failed->in_use) rex::app::RequestShutdown(kInstanceHeldExitCode);
      return Refuse(std::move(failed->message));
    }
    // An older lock file opens in a folder that takes no new ones.
    if (auto refused = CheckPlayerFoldersWritable(paths)) return Refuse(std::move(*refused));
    ConfigurePlayerEnvironment(paths);
#ifdef N3_VULKAN_MISSION_LIVE
    std::string untold;
    if (const auto code = StartVulkanCampaign(paths, line, untold)) {
      rex::app::RequestShutdown(*code);
      if (!untold.empty()) return Refuse(std::move(untold));
      return rex::Ok();  // The SDK opens the log and ends before it loads a driver.
    }
#endif
    return Base::OnConfigure(settings);
  }

  // The UI runs and the game has not started.
  rex::Result<void> OnInit() override {
    SizeXenosWindow(REX_SETTINGS(), this->GetCommandLine(), this->GetUI());
    return Base::OnInit();
  }

  // The SDK destroys the window after this.
  void OnShutdown() override {
    CloseXenosVideoOptions();
    Base::OnShutdown();
  }

  // The SDK's text names its own step: what this program found is said as is.
  void ReportError(std::string_view message) override {
    ShowStartupError(refusal_.empty() ? message : std::string_view(refusal_));
  }

  rex::Result<void> Refuse(std::string message) {
    refusal_ = message;
    return rex::Err(rex::ErrorCategory::kRuntime, std::move(message));
  }

 private:
  PlayerPaths player_paths_;
  std::string refusal_;
};

}  // namespace n3::recomp

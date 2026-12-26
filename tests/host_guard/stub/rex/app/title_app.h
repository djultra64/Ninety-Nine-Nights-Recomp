// Stand-ins for what templates/rexglue-host/main.cpp uses of ReXGlue 0.15.0, so
// its start-up checks run without an SDK. The host build checks the real ones.
#pragma once

#include <expected>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <rex/filesystem/file_system_provider.h>
#include <rex/kernel/title_paths.h>

namespace rex {

enum class ErrorCategory { kRuntime };
struct Error {
  std::string message;
};
template <class T>
using Result = std::expected<T, Error>;
template <class T>
Result<T> Err(ErrorCategory, std::string message) {
  return std::unexpected(Error{std::move(message)});
}

// The layers of rex/setting.h, lowest first: a setting reads as what the highest one gave it.
enum class SettingLayer {
  kDefault, kTitle, kFile, kEnvironment, kCommandLine, kRuntime, kLock
};
struct SettingsRegistry {
  template <class T>
  Result<void> Register(const T&) {
    return {};
  }
  Result<void> SetText(SettingLayer layer, std::string_view name, std::string_view text) {
    values[std::string(name)][layer] = std::string(text);
    return {};
  }
  std::map<std::string, std::map<SettingLayer, std::string>> values;
};

}  // namespace rex

namespace rex::kernel {
enum class TitleExitReason { kNormalExit, kHardExit, kTitleDataError, kBugCheck };
constexpr std::string_view GetTitleExitReasonName(TitleExitReason) { return "exit"; }
}  // namespace rex::kernel

namespace rex::app {

// The exit code the program was last asked to close with, or -1.
inline int requested_exit = -1;
inline void RequestShutdown(int code) { requested_exit = code; }

class TitleApp {
 public:
  TitleApp(const char*, int) {}
  virtual ~TitleApp() = default;

  rex::kernel::TitleRuntime& GetTitleRuntime() { return runtime_; }
  // What Init does with the settings before it parses the command line.
  auto Configure(rex::SettingsRegistry& settings) { return OnConfigure(settings); }
  // What LaunchTitle does before it mounts anything.
  auto Mount() { return CreateGameSource(); }
  // Calls that reached the SDK's own source, which would mount the game.
  int sdk_sources = 0;
  // What the SDK does when the game ends and when it unloads the title.
  void EndTitle(rex::kernel::TitleExitReason reason) { OnTitleExit(reason); }
  void UnloadTitle() { OnTitleUnload(runtime_); }
  // Times the SDK's own exit prompt would have been shown.
  int prompts = 0;

 protected:
  virtual rex::Result<void> OnConfigure(rex::SettingsRegistry&) { return {}; }
  virtual rex::Result<std::shared_ptr<rex::filesystem::IFileSystemProvider>> CreateGameSource() {
    ++sdk_sources;
    return nullptr;
  }
  virtual void OnTitleExit(rex::kernel::TitleExitReason) { ++prompts; }
  virtual void OnTitleUnload(rex::kernel::TitleRuntime&) {}

 private:
  rex::kernel::TitleRuntime runtime_;
};

}  // namespace rex::app

#define REX_TITLE_APP(App) \
  std::unique_ptr<rex::app::TitleApp> MakeHostApp() { return std::make_unique<App>(); }

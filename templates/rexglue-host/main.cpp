// The N3 player program on ReXGlue 0.15.0.

#include <cstddef>
#include <filesystem>
#include <format>
#include <memory>
#include <string>

#include <rex/app/title_app.h>
#include <rex/filesystem/file_system_provider.h>
#include <rex/kernel/title_paths.h>
#include <rex/logging/log_category.h>

#include "generated/default/n3_recomp_init.h"

#include "recomp/xenos_player_app.h"
#include "frame_rate_hooks.h"
#include "xex_guard.h"

namespace {

// A hook that lost to the weak generated function would leave the function map
// at the original, and the game would run without it. List every sub_ override
// in src/ here.
bool HooksInPlace(std::string& error) {
  struct Hook {
    std::size_t address;
    PPCFunc* original;
  };
  static const Hook kHooks[] = {{0x8253A590, __imp__sub_8253A590},
                                {0x8258B6C8, __imp__sub_8258B6C8},
                                {0x8258D160, __imp__sub_8258D160},
                                {0x821A8030, __imp__sub_821A8030},
                                {0x821A8B30, __imp__sub_821A8B30}};
  for (const Hook& hook : kHooks) {
    const PPCFuncMapping* mapping = kPPCFuncMappings;
    while (mapping->host != nullptr && mapping->address != hook.address) ++mapping;
    if (mapping->host == nullptr || mapping->host == hook.original) {
      error = std::format("The N3 hook at {:#010x} is not in the function map of this build.",
                          hook.address);
      return false;
    }
  }
  return true;
}

}  // namespace

class N3RecompApp final : public n3::recomp::XenosPlayerApp<rex::app::TitleApp> {
 public:
  N3RecompApp() : XenosPlayerApp("n3_recomp", GetRecompiledModule()) {}

 protected:
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    if (auto configured = XenosPlayerApp::OnConfigure(settings); !configured) return configured;
    // The command line still wins over this.
#ifdef _WIN32
    return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "d3d12");
#else
    return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "vulkan");
#endif
  }

  // The game ending closes the program: the SDK would ask whether to restart it.
  void OnTitleExit(rex::kernel::TitleExitReason reason) override {
    const bool failed = reason == rex::kernel::TitleExitReason::kTitleDataError ||
                        reason == rex::kernel::TitleExitReason::kBugCheck;
    if (failed) {
      REXLOG_ERROR("N3 the game stopped: {}", rex::kernel::GetTitleExitReasonName(reason));
    } else {
      REXLOG_INFO("N3 the game ended");
    }
    rex::app::RequestShutdown(failed ? 1 : 0);
  }

  void OnTitleUnload(rex::kernel::TitleRuntime& title) override {
    n3::recomp::ResetTitleState();
    XenosPlayerApp::OnTitleUnload(title);
  }

  // The generated code and the hook addresses belong to one XEX: check the one
  // that is about to be mounted and loaded.
  rex::Result<std::shared_ptr<rex::filesystem::IFileSystemProvider>> CreateGameSource() override {
    std::string error;
    if (!HooksInPlace(error)) {
      return rex::Err<std::shared_ptr<rex::filesystem::IFileSystemProvider>>(
          rex::ErrorCategory::kRuntime, error);
    }
    const auto& paths = GetTitleRuntime().GetTitlePaths();
    const std::filesystem::path root = paths.game_root.Get();
    // An empty root is left for the SDK to report.
    if (!root.empty()) {
      if (!n3::VerifyGameExecutable(root, paths.entry.Get(), paths.game_vfs_overlay.Get(),
                                    n3::kSupportedXexSha256, error)) {
        return rex::Err<std::shared_ptr<rex::filesystem::IFileSystemProvider>>(
            rex::ErrorCategory::kRuntime, error);
      }
      REXLOG_INFO("N3 default.xex verified: SHA-256 {}", n3::kSupportedXexSha256);
    }
    return TitleApp::CreateGameSource();
  }
};

REX_TITLE_APP(N3RecompApp)

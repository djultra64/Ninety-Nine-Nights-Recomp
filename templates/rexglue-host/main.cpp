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

#ifdef N3_FPS60_CONTROL
#include <fps60/control.h>
#endif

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
#ifdef N3_FPS60_CONTROL
  // An unrelated strong definition could also differ from the original.
  // Check both identities, using the generated declarations in this TU.
  struct Observer {
    std::size_t address;
    PPCFunc* original;
    PPCFunc* expected;
  };
  static const Observer observers[] = {
      {0x8253A590, __imp__sub_8253A590, sub_8253A590},
      {0x8258B6C8, __imp__sub_8258B6C8, sub_8258B6C8},
      {0x8258D160, __imp__sub_8258D160, sub_8258D160},
      {0x821A8030, __imp__sub_821A8030, sub_821A8030},
      {0x821A8B30, __imp__sub_821A8B30, sub_821A8B30},
      {0x8223FC78, __imp__sub_8223FC78, sub_8223FC78},
      {0x8223FD68, __imp__sub_8223FD68, sub_8223FD68},
      {0x8224E0B8, __imp__sub_8224E0B8, sub_8224E0B8},
      {0x8223FE70, __imp__sub_8223FE70, sub_8223FE70},
      {0x8225FBE8, __imp__sub_8225FBE8, sub_8225FBE8},
      {0x8252EF40, __imp__sub_8252EF40, sub_8252EF40},
      {0x8252F760, __imp__sub_8252F760, sub_8252F760},
      {0x82240418, __imp__sub_82240418, sub_82240418},
      {0x8224B310, __imp__sub_8224B310, sub_8224B310},
      {0x8224BC98, __imp__sub_8224BC98, sub_8224BC98},
      {0x823AA520, __imp__sub_823AA520, sub_823AA520},
#ifdef N3_FPS60_SDK
      {0x8224D1E8, __imp__sub_8224D1E8, sub_8224D1E8},
      {0x8224CF28, __imp__sub_8224CF28, sub_8224CF28},
      {0x82250078, __imp__sub_82250078, sub_82250078},
      {0x8226DF50, __imp__sub_8226DF50, sub_8226DF50},
      {0x8224DE10, __imp__sub_8224DE10, sub_8224DE10},
      {0x82251D38, __imp__sub_82251D38, sub_82251D38},
      {0x8224AF78, __imp__sub_8224AF78, sub_8224AF78},
      {0x8224C3C0, __imp__sub_8224C3C0, sub_8224C3C0},
      {0x82089EE0, __imp__sub_82089EE0, sub_82089EE0},
      {0x8224BA50, __imp__sub_8224BA50, sub_8224BA50},
      {0x8224C048, __imp__sub_8224C048, sub_8224C048},
      {0x82249478, __imp__sub_82249478, sub_82249478},
      {0x8229F040, __imp__sub_8229F040, sub_8229F040},
      {0x8226E330, __imp__sub_8226E330, sub_8226E330},
      {0x8224CB18, __imp__sub_8224CB18, sub_8224CB18},
      {0x823A93C0, __imp__sub_823A93C0, sub_823A93C0},
      {0x823A3938, __imp__sub_823A3938, sub_823A3938},
      {0x823A8A40, __imp__sub_823A8A40, sub_823A8A40},
      {0x823A9098, __imp__sub_823A9098, sub_823A9098},
      {0x823AB368, __imp__sub_823AB368, sub_823AB368},
      {0x823AFFB8, __imp__sub_823AFFB8, sub_823AFFB8},
      {0x8224D410, __imp__sub_8224D410, sub_8224D410},
      {0x822CF938, __imp__sub_822CF938, sub_822CF938},
      {0x822C93A0, __imp__sub_822C93A0, sub_822C93A0},
      {0x82278DF8, __imp__sub_82278DF8, sub_82278DF8},
      {0x8229D598, __imp__sub_8229D598, sub_8229D598},
      {0x8229D678, __imp__sub_8229D678, sub_8229D678},
      {0x8229E898, __imp__sub_8229E898, sub_8229E898},
      {0x8226F630, __imp__sub_8226F630, sub_8226F630},
      {0x822AD078, __imp__sub_822AD078, sub_822AD078},
      {0x821460E0, __imp__sub_821460E0, sub_821460E0},
      {0x8229F1B0, __imp__sub_8229F1B0, sub_8229F1B0},
      {0x8226EC70, __imp__sub_8226EC70, sub_8226EC70},
      {0x821FA590, __imp__sub_821FA590, sub_821FA590},
      {0x822988D0, __imp__sub_822988D0, sub_822988D0},
      {0x82296890, __imp__sub_82296890, sub_82296890},
      {0x822C92D8, __imp__sub_822C92D8, sub_822C92D8},
      {0x823A6C50, __imp__sub_823A6C50, sub_823A6C50},
#endif
      {0x823A4030, __imp__sub_823A4030, sub_823A4030},
      {0x823A85F0, __imp__sub_823A85F0, sub_823A85F0},
      {0x8224C858, __imp__sub_8224C858, sub_8224C858},
      {0x82296120, __imp__sub_82296120, sub_82296120},
      {0x822CDDE8, __imp__sub_822CDDE8, sub_822CDDE8},
      {0x822CF4B8, __imp__sub_822CF4B8, sub_822CF4B8},
      {0x82295990, __imp__sub_82295990, sub_82295990},
      {0x822B9168, __imp__sub_822B9168, sub_822B9168},
      {0x822B9358, __imp__sub_822B9358, sub_822B9358},
      {0x823A03E8, __imp__sub_823A03E8, sub_823A03E8},
      {0x823A0458, __imp__sub_823A0458, sub_823A0458},
  };
  for (const auto& hook : observers) {
    const PPCFuncMapping* mapping = kPPCFuncMappings;
    while (mapping->host && mapping->address != hook.address) ++mapping;
    if (!mapping->host || mapping->host == hook.original || mapping->host != hook.expected) {
      error = std::format("Unexpected N3 observer at {:#010x}.", hook.address);
      return false;
    }
  }
#endif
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
#if defined(_WIN32) && !defined(N3_VULKAN_MISSION_LIVE)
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

#ifdef N3_FPS60_CONTROL
#ifdef N3_FPS60_SDK
  rex::Result<void> OnInit() override {
    auto result = XenosPlayerApp::OnInit();
#else
  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    auto result = XenosPlayerApp::OnTitleLaunch(title);
#endif
    if (result) {
      const auto path = [](const char* name) {
        return n3::recomp::PathFromUtf8(rex::platform::GetEnvironmentValue(name).value_or(""));
      };
      bool variants = false;
// The mission renderer draws every campaign: nothing gives its place to the views.
#if defined(N3_FPS60_SDK) && !defined(N3_VULKAN_MISSION_LIVE)
      variants = rex::platform::GetEnvironmentValue("N3_FPS60_VIEWS").value_or("") == "60";
#endif
      if (!n3::fps60::StartControl(path("N3_FPS60_TRACE"), path("N3_FPS60_ARM"), variants)) {
        if (variants) {
          return rex::Err(rex::ErrorCategory::kRuntime,
                          "N3 could not start the requested 60 FPS interpolation.");
        }
        REXLOG_ERROR("N3 control disabled. Check the observer registration and absolute trace and arm paths.");
      }
    }
    return result;
  }
#endif

#ifdef N3_FPS60_SDK
  void OnShutdown() override {
    // OnStop has now also detached the GPU. Unload alone only stops the guest.
    if (!n3::fps60::StopControl()) REXLOG_ERROR("N3 control could not save the private trace.");
    XenosPlayerApp::OnShutdown();
  }
#endif

  void OnTitleUnload(rex::kernel::TitleRuntime& title) override {
#ifdef N3_FPS60_SDK
    n3::fps60::EndGuestObservation();
#elif defined(N3_FPS60_CONTROL)
    if (!n3::fps60::StopControl()) REXLOG_ERROR("N3 control could not save the private trace.");
#endif
    n3::recomp::ResetTitleState();
    XenosPlayerApp::OnTitleUnload(title);
  }

  // The generated code and the hook addresses belong to one XEX: check the one
  // that is about to be mounted and loaded.
  rex::Result<std::shared_ptr<rex::filesystem::IFileSystemProvider>> CreateGameSource() override {
#ifdef N3_FPS60_SDK
    // A second load follows detach of the first title. Retire this one-shot
    // observer before another CP is created, retaining the trace until shutdown.
    if (!n3::fps60::ActiveControl()) n3::fps60::RemoveGpu();
#endif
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

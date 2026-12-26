// Runs the start-up of the player's program inside the SDK's own App::Init,
// without the game or a window. tests/xenos_host_test.py drives it and reads the
// "probe:" lines.
#include "recomp/xenos_player_app.h"

#include "frame_rate_hooks.h"
#include "recomp/xenos_video_options_hooks.h"

#include <rex/ppc/context.h>
#include <rex/app/app.h>
#include <rex/cli.h>
#include <rex/path_settings.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_system.h>

#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

// The hook that skips the engine's wait when the game is uncapped, and the
// guest functions the other hooks wrap; no scenario reaches those.
bool N3SkipFrameWait(PPCRegister& clocks);
extern "C" void __imp__sub_8258B6C8(PPCContext&, std::uint8_t*) {}
extern "C" void __imp__sub_8258D160(PPCContext&, std::uint8_t*) { std::abort(); }
extern "C" void sub_8258B6C8(PPCContext&, std::uint8_t*);
extern "C" void __imp__sub_821A8030(PPCContext&, std::uint8_t*) { std::abort(); }
extern "C" void __imp__sub_821A8B30(PPCContext&, std::uint8_t*) { std::abort(); }
extern "C" void sub_821272F0(PPCContext&, std::uint8_t*) { std::abort(); }
extern "C" void sub_821CB2C8(PPCContext&, std::uint8_t*) { std::abort(); }
extern "C" void sub_821CD950(PPCContext&, std::uint8_t*) { std::abort(); }

namespace {

// SHA-256 of "abc", the stand-in for the game's XEX.
constexpr std::string_view kStandInXexSha256 =
    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";

void Print(std::string_view key, std::string_view value) {
  std::cout << "probe:" << key << '=' << value << std::endl;
}

// The options the GPU plugin, which no scenario loads, and the presentation
// patch would register. A value written before then waits for them.
class PluginSettings final : public rex::SettingOwner {
 public:
  PluginSettings() : SettingOwner("gpu.xenos") {}
  REX_SETTING(std::string, swap_post_effect, "none", "Stands in for the plugin's");
};
class PresentationSettings final : public rex::SettingOwner {
 public:
  PresentationSettings() : SettingOwner("gpu") {}
  REX_SETTING(bool, present_allow_tearing, true, "Stands in for the patched SDK's");
};

// The toggle keys of the SDK's panels, which register with its overlays.
class OverlayKeys final : public rex::SettingOwner {
 public:
  OverlayKeys() : SettingOwner("ui.bind") {}
  REX_SETTING(std::string, debug, "F3", "Stands in for the debug panel's key");
  REX_SETTING(std::string, console, "Grave", "Stands in for the console's key");
  REX_SETTING(std::string, settings, "F4", "Stands in for the settings panel's key");
  REX_SETTING(std::string, achievements, "F7", "Stands in for the achievements panel's key");
};

void PrintSetting(rex::SettingsRegistry& settings, std::string_view name) {
  const auto found = settings.Find(name);
  Print(name, found ? std::string_view((*found)->GetText()) : std::string_view("<unregistered>"));
}

// The player's changes on the Video page while the game runs, as the arrows and
// the accept button of a row: "vsync-previous filter-next".
void ChangeOptions(rex::SettingsRegistry& settings, std::string_view changes) {
  auto& options = n3::recomp::XenosPlayerVideoOptions();
  std::istringstream words{std::string(changes)};
  for (std::string word; words >> word;) {
    const auto button = word.starts_with("vsync") ? n3::recomp::kVSyncButton
                                                  : n3::recomp::kAnisotropicButton;
    options.Open();
    options.Handle(button, word.ends_with("-next") ? 9u : 8u);
    const auto action = options.Handle(button, 0);
    Print("menu." + word,
          action == n3::recomp::XenosVideoOptionsAction::Consume ? "consumed" : "failed");
  }
  for (const auto name : {"gpu.present_allow_tearing", "gpu.anisotropic_override"}) {
    const auto found = settings.Find(name);
    Print("after." + std::string(name), found ? (*found)->GetText() : "<unregistered>");
  }
}

class ProbeApp final : public n3::recomp::XenosPlayerApp<rex::app::App> {
 public:
  ProbeApp() : XenosPlayerApp("n3_recomp") { supported_xex = kStandInXexSha256; }

 protected:
  // The patched SDK registers the presentation setting itself. With an SDK that
  // lacks it, the stand-in is used unless N3_PROBE_UNPATCHED asks for its absence.
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    if (!settings.Find("gpu.present_allow_tearing") && !std::getenv("N3_PROBE_UNPATCHED")) {
      static PresentationSettings presentation;
      if (auto registered = settings.Register(presentation); !registered) return registered;
    }
    return XenosPlayerApp::OnConfigure(settings);
  }

  // Every layer has been applied and the log is open.
  rex::Result<void> OnInit() override {
    if (auto initialized = XenosPlayerApp::OnInit(); !initialized) return initialized;
    auto& settings = REX_SETTINGS();
    Print("started", "1");
    Print("app.user_root", n3::recomp::Utf8Path(REX_PATHS().user_root.Get()));
    Print("app.cache_root", n3::recomp::Utf8Path(REX_PATHS().cache_root.Get()));
    Print("config_file", n3::recomp::Utf8Path(REX_PATHS().config_file.Get()));
    Print("game", n3::recomp::Utf8Path(player_paths().game));
    for (const auto name : {"app.root", "app.log_root", "log.file_name", "n3.frame_rate",
                            "gpu.vsync", "gpu.vblank_rate"})
      PrintSetting(settings, name);
    // What the runtime takes for the guest's screen when it loads the title.
    Print("guest_refresh_hz",
          std::to_string(static_cast<int>(GetUI().GetVideoMode().refresh_rate)));
    // Code that writes later does not undo what the player's program chose.
    for (const auto layer : {rex::SettingLayer::kRuntime, rex::SettingLayer::kLock})
      (void)settings.SetText(layer, "n3.frame_rate", "0");
    static PluginSettings plugin;
    if (auto registered = settings.Register(plugin); !registered) return registered;
    for (const auto name : {"ui.fullscreen", "kernel.user_language", "gpu.present_allow_tearing",
                            "gpu.anisotropic_override", "gpu.resolution_scale_x",
                            "gpu.resolution_scale_y", "gpu.xenos.swap_post_effect"})
      PrintSetting(settings, name);
    Print("row.vsync",
          n3::recomp::XenosPlayerVideoOptions().Label(n3::recomp::VideoRow::VSync));
    if (const char* changes = std::getenv("N3_PROBE_MENU")) ChangeOptions(settings, changes);
    static OverlayKeys keys;
    if (auto registered = settings.Register(keys); !registered) return registered;
    for (const auto name : {"ui.bind.debug", "ui.bind.console", "ui.bind.settings",
                            "ui.bind.achievements", "ui.achievement_notifications"})
      PrintSetting(settings, name);
    // A movie the guest opened, and the title unloading with it still open.
    PPCContext context{};
    context.r3.u32 = 0x1000;
    sub_8258B6C8(context, nullptr);
    Print("movie_open", n3::recomp::MovieOpen() ? "1" : "0");
    n3::recomp::ResetTitleState();
    Print("movie_open_after_unload", n3::recomp::MovieOpen() ? "1" : "0");
    PPCRegister clocks{};
    Print("skips_wait", N3SkipFrameWait(clocks) ? "1" : "0");
#ifdef __linux__
    const char* mesa = std::getenv("MESA_SHADER_CACHE_DIR");
    Print("mesa_cache", mesa ? mesa : "");
#endif
    return rex::Ok();
  }
};

int ProbeEntry(const rex::CLIArgList& args) {
  ProbeApp app;
  (void)app.Init(args);
  return app.Shutdown();
}

}  // namespace

REX_DETAIL_ENTRY_POINTS(ProbeEntry)

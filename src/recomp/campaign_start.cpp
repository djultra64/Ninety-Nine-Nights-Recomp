#include "recomp/campaign_start.h"

#include "fps60/mission_stream.h"
#include "n3_campaign_recipe.h"
#include "recomp/campaign_preparer.h"
#include "recomp/campaign_screen.h"
#include "recomp/scene_notice.h"
#include "recomp/xenos_video_options_hooks.h"

#include <rex/app/app.h>
#include <rex/cli.h>
#include <rex/hid/input_system.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/platform/process.h>
#include <rex/ui/ui_system.h>

#include <SDL3/SDL_cpuinfo.h>

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>

namespace n3::recomp {
namespace {

static_assert(NoticeOfSceneFailure(mission::kMapFailure) == SceneNotice::MapNotLoaded &&
              NoticeOfSceneFailure(mission::kDataFailure) == SceneNotice::DamagedData);

// The folder this program handed to the scene. Set before any driver loads.
std::filesystem::path campaign_folder;

bool NoDialogs() { return rex::platform::GetEnvironmentValue("N3_NO_DIALOGS") == "1"; }

bool ClosingButtonDown() {
  auto* const input = REX_INPUT();
  if (!input) return false;
  for (const auto key : {rex::VirtualKey::kReturn, rex::VirtualKey::kEscape, rex::VirtualKey::kSpace}) {
    if (input->IsKeyDown(key)) return true;
  }
  for (rex::u32 user = 0; user < rex::hid::IInputSystem::kMaxUsers; ++user) {
    const auto pad = input->GetState(user);
    if (pad && (pad->state.buttons & (rex::hid::kPadA | rex::hid::kPadB | rex::hid::kPadStart)))
      return true;
  }
  return false;
}

// Over the game's window. It does not take the input:
// blocking the pads would also hide them from here. The program ends with it.
class SceneFailureDialog final : public rex::ui::DialogBase {
 public:
  SceneFailureDialog(SceneNoticeText text, settings::Language language)
      : text_(text), language_(language) {}

  bool Draw(ImGuiIO& io) override {
    const auto now = std::chrono::steady_clock::now();
    if (!start_) start_ = now;
    if (gate_.Closes(std::chrono::duration<double>(now - *start_).count(), ClosingButtonDown()))
      return false;

    const ImVec2 screen = io.DisplaySize;
    const float letter = std::max(16.0f, std::min(screen.y / 30.0f, screen.x / 42.0f));
    ImGui::SetNextWindowPos({screen.x * 0.5f, screen.y * 0.5f}, ImGuiCond_Always, {0.5f, 0.5f});
    // A fixed width: a window that fits its text and a text that wraps to its
    // window would shrink each other.
    ImGui::SetNextWindowSize({std::min(screen.x * 0.9f, letter * 32.0f), 0.0f}, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {letter, letter});
    ImGui::Begin("##n3_scene_failure", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoInputs);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::PushFont(nullptr, letter * 1.3f);
    ImGui::TextUnformatted(text_.title);
    ImGui::PopFont();
    ImGui::PushFont(nullptr, letter);
    ImGui::Spacing();
    ImGui::TextUnformatted(text_.body);
    ImGui::Spacing();
    ImGui::TextUnformatted(SceneNoticeHintText(SceneNoticeHint::Close, language_));
    ImGui::PopFont();
    ImGui::PopTextWrapPos();
    ImGui::End();
    ImGui::PopStyleVar();
    return true;
  }
  void OnClose() override { rex::app::RequestShutdown(1); }

 private:
  SceneNoticeText text_;
  settings::Language language_;
  SceneNoticeGate gate_;
  std::optional<std::chrono::steady_clock::time_point> start_;
};

// From the thread that presents, or from the one that loads the maps.
void SceneFailed(std::uint32_t cause, const char* reason) noexcept {
  static std::atomic_flag told;
  if (told.test_and_set()) return;
  try {
    REXLOG_ERROR("N3 the Vulkan campaign cannot go on: {}", reason);
    if (cause == mission::kDataFailure) {
      if (campaign_folder.empty()) {
        REXLOG_ERROR("N3 that data is the development folder of the environment, not the player's");
        cause = 2;
      } else {
        UnsealCampaign(campaign_folder);
      }
    }
    auto* const ui = REX_UI();
    if (!ui || NoDialogs()) return rex::app::RequestShutdown(1);
    ui->PostTask([ui, notice = NoticeOfSceneFailure(cause)] {
      const auto language = XenosPlayerVideoOptions().ActiveLanguage();
      const auto text = SceneNoticeWords(notice, language);
      ui->AddDialog(std::make_unique<SceneFailureDialog>(text, language));
    });
  } catch (...) {
    rex::app::RequestShutdown(1);
  }
}

// Without a window: for an installation, or where SDL has no way to show one.
bool PrepareInConsole(const CampaignSetup& setup, const std::function<void(std::string_view)>& log,
                      settings::Language language, std::string& error) {
  const auto fault = PrepareCampaign(setup, {RunSdlProcess,
                                             [](int done) {
                                               std::printf("%d/%d\n", done, kCampaignMaps);
                                               std::fflush(stdout);
                                             },
                                             [] { return rex::app::IsShutdownRequested(); }, log});
  if (const auto notice = NoticeOf(fault)) {
    const auto text = SceneNoticeWords(*notice, language);
    error = std::string(text.title) + ". " + text.body;
  }
  return fault == CampaignFault::None;
}

}  // namespace

std::optional<int> StartVulkanCampaign(const PlayerPaths& paths, const rex::CLIArgList& line,
                                       std::string& error) {
  n3_scene_bind_failure(SceneFailed);
  const bool only_prepare = line.Has("n3.prepare_campaign");
  if (!only_prepare && n3_scene_requested()) {
    REXLOG_WARN("N3 the Vulkan campaign uses the development data of the environment");
    return std::nullopt;
  }
  CampaignSetup setup{rex::platform::GetExecutableFolder() / "preparer", paths.game / "data",
                      paths.user / "cache" / "vulkan-campaign", kCampaignRecipe,
                      CampaignJobs(SDL_GetNumLogicalCPUCores(), SDL_GetSystemRAM())};
  const auto folder = CampaignFolder(setup);
  const auto log = [](std::string_view text) {
    REXLOG_WARN("{}", text);
    std::fprintf(stderr, "%.*s\n", static_cast<int>(text.size()), text.data());
  };
  if (CampaignReady(folder, setup.recipe)) {
    RemoveOtherCampaigns(setup);
  } else {
    const auto start = std::chrono::steady_clock::now();
    const auto& options = XenosPlayerVideoOptions();
    const auto language = options.ActiveLanguage();
    auto end = CampaignScreenEnd::NoWindow;
    if (!only_prepare && !NoDialogs()) {
      end = ShowCampaignScreen(setup, {language,
                                       options.ActiveDisplayMode() == settings::DisplayMode::Fullscreen,
                                       [] { return rex::app::IsShutdownRequested(); }, log});
      if (end == CampaignScreenEnd::Left) return 0;
    }
    if (end == CampaignScreenEnd::NoWindow && !PrepareInConsole(setup, log, language, error))
      return 1;
    REXLOG_INFO("N3 the Vulkan campaign was prepared in {:.0f} s with {} processes",
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
                setup.jobs);
  }
  if (only_prepare) return 0;
  REXLOG_INFO("N3 Vulkan campaign: {}", Utf8Path(folder));
  campaign_folder = folder;
  n3_scene_bind_campaign(Utf8Path(folder).c_str());
  return std::nullopt;
}

}  // namespace n3::recomp

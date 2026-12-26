#include "recomp/xenos_video_options_hooks.h"

#include "generated/default/n3_recomp_init.h"
#include "recomp/game_language.h"
#include "recomp/xenos_sdl.h"
#include "recomp/xenos_window_size.h"

#include <rex/kernel/heap.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include <rex/platform/process.h>
#include <rex/ppc/context.h>
#include <rex/setting.h>
#include <rex/ui/ui_system.h>

#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string_view>

// The guest functions used here: sub_821272F0 plays a sound, sub_821CB2C8 moves
// the focus, sub_821CD950 sets a control's text, sub_821A8030 opens the options
// screen and sub_821A8B30 takes its layer's events.

namespace n3::recomp {
namespace {

XenosVideoOptions options;
// Of the options screen that is open.
XenosOptionsPage page;
std::optional<WindowSize> window_size;
std::optional<UiDisplayModeQueue> display_queue;

enum class Takes { Value, Switch };

// The value the command line gives the option, by its name or by the one RC2
// took: "true" for a bare flag, and the last one wins, as in the SDK. Only a
// switch has the --no- form, which the SDK ignores on the rest.
std::optional<std::string> Given(const rex::CLIArgList& line, Takes takes, std::string_view name,
                                 std::string_view old_name = {}) {
  const auto named = [&](std::string_view given) {
    return given == name || (!old_name.empty() && given == old_name);
  };
  std::optional<std::string> found;
  for (const auto& option : line.GetOptions()) {
    const std::string_view given = option.name;
    if (named(given))
      found = option.value.value_or("true");
    else if (takes == Takes::Switch && given.starts_with("no-") && named(given.substr(3)))
      found = "false";
  }
  return found;
}

bool Truth(std::string_view text) {
  return text != "false" && text != "0" && text != "off" && text != "no";
}

bool Write(rex::SettingsRegistry& settings, std::string_view name, std::string_view value) {
  // Above the environment; the command line is left alone by not calling this.
  if (auto set = settings.SetText(rex::SettingLayer::kRuntime, name, value); !set) {
    REXLOG_WARN("N3: {} was not set to {}: {}", name, value, set.error().GetDescription());
    return false;
  }
  return true;
}

// What the command line holds the option at. The SDK has read what it says by the
// new name; one of RC2's it may not read, and is written to the new one here.
std::optional<std::string> Held(rex::SettingsRegistry& settings, const rex::CLIArgList& line,
                                Takes takes, std::string_view name, std::string_view old_name) {
  const auto value = Given(line, takes, name, old_name);
  if (value && value != Given(line, takes, name)) Write(settings, name, *value);
  return value;
}

std::string Current(rex::SettingsRegistry& settings, std::string_view name,
                    std::string_view fallback) {
  const auto found = settings.Find(name);
  return found ? (*found)->GetText() : std::string(fallback);
}

void SettleLanguage(rex::SettingsRegistry& settings, const rex::CLIArgList& line) {
  static constexpr std::string_view kName = "kernel.user_language";
  std::uint32_t language = 1;  // English.
  std::optional<std::uint32_t> forced;
  if (const auto asked = Held(settings, line, Takes::Value, kName, "user_language")) {
    const auto supported = SupportedGameLanguage(*asked);
    if (!supported) REXLOG_WARN("N3: unsupported language '{}', falling back to English", *asked);
    forced = language = supported.value_or(1);
  }
  SettleXenosLanguage(options, {[&forced] { return forced; },
                                [&language](std::uint32_t saved) { language = saved; },
                                [&language] { return language; }});
  Write(settings, kName, std::to_string(language));
  REXLOG_INFO("N3 game language {} from the {}", language, forced ? "command line" : "profile");
}

// The presentation policy, before the presentation exists.
void SettleVSync(rex::SettingsRegistry& settings, const rex::CLIArgList& line) {
  // The player's program presents with D3D12 on Windows and Vulkan elsewhere.
#ifdef _WIN32
  constexpr auto backend = XenosBackend::D3D12;
#else
  constexpr auto backend = XenosBackend::Vulkan;
#endif
  static constexpr std::string_view kTearing = "gpu.present_allow_tearing";
  bool held = false;
  // An SDK without the presentation patch has no setting to apply the choice:
  // nothing then holds the row, which shows that it is not in effect.
  const bool policy = settings.Find(kTearing).has_value();
  const bool taken = SettleXenosVSync(
      options, backend,
      {[&line, &held, policy](std::string_view name) {
         const bool given = policy && Given(line, Takes::Switch, name).has_value();
         held = held || given;
         return given;
       },
       [&settings, &line](std::string_view name) {
         if (const auto given = Given(line, Takes::Switch, name)) return Truth(*given);
         // The backend's permissions register with its plugin, granted.
         return Truth(Current(settings, name, "true"));
       },
       [&settings](bool permit) {
         return settings.Find(kTearing).has_value() &&
                Write(settings, kTearing, permit ? "true" : "false");
       }});
  if (!taken) {
    REXLOG_WARN("N3 Xenos VSync: this SDK did not take the presentation policy");
  } else {
    REXLOG_INFO("N3 Xenos VSync from the {}: {} {}", held ? "command line" : "profile", kTearing,
                Current(settings, kTearing, "unregistered"));
  }
}

void SettleFilter(rex::SettingsRegistry& settings, const rex::CLIArgList& line) {
  static constexpr std::string_view kName = "gpu.anisotropic_override";
  const auto forced = Held(settings, line, Takes::Value, kName, "anisotropic_override");
  const bool taken = SettleXenosAnisotropic(
      options, {[&forced] { return forced.has_value(); },
                [&forced] {
                  int level = 3;
                  if (forced)
                    std::from_chars(forced->data(), forced->data() + forced->size(), level);
                  return level;
                },
                [&settings](int level) {
                  return Write(settings, kName, std::to_string(level));
                }});
  if (!taken) {
    REXLOG_WARN("N3 Xenos texture filter: the SDK did not take the saved level");
  } else {
    REXLOG_INFO("N3 Xenos texture filter {} from the {}", options.Value(VideoRow::Anisotropic),
                forced ? "command line" : "profile");
  }
}

// The fullscreen setting, and the choice of the game's own menu while it runs.
void OpenDisplayQueue(rex::SettingsRegistry& settings, rex::ui::IUISystem& ui) {
  display_queue.emplace(
      [&ui](std::function<void()> function) {
        ui.PostTask(std::move(function));
        return true;
      },
      [&settings, &ui](settings::DisplayMode mode) {
        if (!Write(settings, "ui.fullscreen",
                   mode == settings::DisplayMode::Fullscreen ? "true" : "false")) {
          REXLOG_ERROR("N3 Xenos options could not change the display mode");
          return;
        }
#ifdef __linux__
        // After the SDK's own posted change of the window.
        if (window_size && mode == settings::DisplayMode::Windowed)
          ui.PostTask([] { FitWaylandWindow(window_size->logical); });
#endif
      });
  options.SetDisplayModeRequest(RequestXenosDisplayMode);
}

// Guest memory checked against its pages' protection, which does not say whether
// a page is committed: no full guarantee against a fault.

std::optional<std::uint32_t> TryReadWord(std::uint32_t address) {
  const auto* memory = REX_GUEST_MEMORY();
  if (!memory || address % 4) return std::nullopt;
  return memory->GetView().TryLoad<std::uint32_t>(address);
}

// For the words where unreadable and zero mean the same.
std::uint32_t ReadWord(std::uint32_t address) {
  return TryReadWord(address).value_or(0);
}

bool WordWritable(std::uint32_t address) {
  const auto* memory = REX_GUEST_MEMORY();
  return memory && !(address % 4) &&
         memory->GetView().TryTranslateVirtual<const std::uint8_t*>(
             address, rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite);
}

// Calls guest code from a hook. The generated code passes the thread context by
// reference all the way to these hooks, which is what CallGuestInPlace needs;
// report it once if that ever stops being true.
template <typename Arguments>
void CallGuest(PPCContext& ctx, std::uint8_t* base, PPCFunc* function, Arguments arguments) {
  static bool reported = false;
  if (!reported && rex::ppc::GetBoundThread().ctx != &ctx) {
    REXLOG_ERROR("N3 Xenos options hook is not running on the thread context");
    reported = true;
  }
  CallGuestInPlace(ctx, [&](PPCContext& call) {
    arguments(call);
    function(call, base);
  });
}

bool SetLabel(PPCContext& ctx, std::uint8_t* base, std::uint32_t control,
              const std::string& label) {
  auto* runtime = REX_RUNTIME();
  if (!runtime) return false;
  auto& heap = runtime->GetGuestHeap();
  const auto length = static_cast<std::uint32_t>(label.size() + 1);
  const auto text = heap.SystemHeapAlloc(length);
  if (!text) {
    REXLOG_ERROR("N3 Xenos options could not allocate guest text");
    return false;
  }
  std::memcpy(runtime->GetGuestMemory().GetView().TranslateVirtual(text), label.c_str(), length);
  CallGuest(ctx, base, sub_821CD950, [&](PPCContext& call) {
    call.r3.u64 = control;
    call.r4.u64 = text;
  });
  heap.SystemHeapFree(text);
  return true;
}

// The original rows step their value in sub_821DC710, which plays its sound only
// when the value changes, and the screen plays another when B leaves it. Our rows
// and pages are not the game's, so call them directly.
void PlayMenuSound(PPCContext& ctx, std::uint8_t* base, XenosSound which) {
  const auto sound = ReadWord(0x82B47454);
  if (!sound) return;
  CallGuest(ctx, base, sub_821272F0, [&](PPCContext& call) {
    call.r3.u64 = sound;
    call.r4.u64 = 0;
    call.r5.u64 = which == XenosSound::Back ? 0x8204A2E8 : 0x8204A974;
    call.r6.u64 = 0;
    call.r7.u64 = 0;
    call.r8.u64 = 0;
  });
}

// The guest of one hook call.
XenosMenuGuest MenuGuest(PPCContext& ctx, std::uint8_t* base) {
  return {TryReadWord,
          [](std::uint32_t address, std::uint32_t value) {
            if (const auto* memory = REX_GUEST_MEMORY())
              (void)memory->GetView().TryStore<std::uint32_t>(address, value);
          },
          WordWritable,
          [&ctx, base](std::uint32_t text, const std::string& label) {
            return SetLabel(ctx, base, text, label);
          },
          [&ctx, base](XenosSound which) { PlayMenuSound(ctx, base, which); },
          [&ctx, base](std::uint32_t control) {
            // The game's own focus change, which tells both controls.
            CallGuest(ctx, base, sub_821CB2C8, [&](PPCContext& call) { call.r3.u64 = control; });
          },
          [](std::string_view message) { REXLOG_WARN("{}", message); }};
}

bool IsOptionsPage(std::uint32_t layer) {
  // SN_Option2's vtable and its back-pointer to the owning options screen.
  if (!layer || ReadWord(layer) != 0x8204B53C) return false;
  const auto owner = ReadWord(layer + 176);
  return owner && ReadWord(owner + 56) == layer;
}

}  // namespace

std::optional<ProfileFailure> SettleXenosChoices(rex::SettingsRegistry& settings,
                                                 const rex::CLIArgList& line,
                                                 rex::ui::IUISystem& ui,
                                                 const std::filesystem::path& profile) {
  OpenDisplayQueue(settings, ui);
  const auto forced = Held(settings, line, Takes::Switch, "ui.fullscreen", "fullscreen");
  const int draw_scale = LoadXenosVideoOptions(
      options, profile,
      {[&forced] { return forced.has_value(); },
       [&forced] { return !forced || Truth(*forced); },
       [&settings](bool on) { return Write(settings, "ui.fullscreen", on ? "true" : "false"); }});
  if (!draw_scale) {
    return ProfileFailure{"N3 cannot open the profile folder " + Utf8Path(profile) +
                              ". Close any other copy of the game, and check that the folder can "
                              "be written.",
                          options.ProfileInUse()};
  }
  REXLOG_INFO("N3 Xenos display mode {} from the {}",
              options.ActiveDisplayMode() == settings::DisplayMode::Fullscreen ? "fullscreen"
                                                                               : "windowed",
              forced ? "command line" : "profile");
  SettleLanguage(settings, line);
  SettleVSync(settings, line);
  SettleFilter(settings, line);
  // The record governs the draw scale, whatever else asks.
  Write(settings, "gpu.resolution_scale_x", std::to_string(draw_scale));
  Write(settings, "gpu.resolution_scale_y", std::to_string(draw_scale));
  const bool effect_held =
      Held(settings, line, Takes::Value, "gpu.xenos.swap_post_effect", "swap_post_effect")
          .has_value();
  if (const auto effect = XenosSwapEffect(options.ActiveAA(), effect_held))
    Write(settings, "gpu.xenos.swap_post_effect", *effect);
  REXLOG_INFO("N3 Xenos resolution {}: internal {}x{}, anti-aliasing {}", options.Label(),
              1280 * draw_scale, 720 * draw_scale, options.Value(VideoRow::AntiAliasing));
  return std::nullopt;
}

void SizeXenosWindow(rex::SettingsRegistry& settings, const rex::CLIArgList& line,
                     rex::ui::IUISystem& ui) {
  if (ui.IsHeadless()) return;
  const auto user_set = [&line](std::string_view name) {
    std::string variable = "REX_UI_";
    for (const char c : name) variable += static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return line.Has(name) || line.Has("ui." + std::string(name)) ||
           rex::platform::GetEnvironmentValue(variable).has_value();
  };
  int monitor = 0;
  const auto text = Current(settings, "ui.monitor", "0");
  std::from_chars(text.data(), text.data() + text.size(), monitor);
#ifdef _WIN32
  const auto area = QueryWindowArea(monitor);
#else
  const auto area = QuerySdlWindowArea(monitor);
#endif
  if (area) {
    REXLOG_INFO("N3 desktop work area: {}x{} pixels at {}% scale", area->work_width,
                area->work_height, area->dpi * 100 / 96);
  } else {
    REXLOG_WARN("N3 desktop work area unknown; the window asks for the chosen size");
  }
  // Also when booting fullscreen: leaving it restores this size.
  window_size = ChooseXenosWindowSize(options.ActiveOutput(), user_set, area);
  if (!window_size) return;
#ifdef __linux__
  const auto request = window_size->Request(UsesWaylandVideo());
#else
  const auto request = window_size->Request(false);
#endif
  // The SDK takes the guest video mode from the window size unless a resolution
  // names it, so name the game's own before sizing the window.
  for (const auto& [name, value] :
       std::initializer_list<std::pair<std::string_view, std::string>>{
           {"ui.resolution", "1280x720"},
           {"ui.window_width", std::to_string(request.width)},
           {"ui.window_height", std::to_string(request.height)}}) {
    if (auto set = settings.SetText(rex::SettingLayer::kTitle, name, value); !set)
      REXLOG_ERROR("N3 Xenos options could not size the window: {}", set.error().GetDescription());
  }
  ui.ApplyWindowSize();
#ifdef __linux__
  if (options.ActiveDisplayMode() == settings::DisplayMode::Windowed)
    ui.PostTask([] { FitWaylandWindow(window_size->logical); });
#endif
  const auto pixels = window_size->pixels;
  REXLOG_INFO("N3 window size for windowed mode: {}x{}{}", pixels.width, pixels.height,
              pixels != options.ActiveOutput() ? " (shrunk to fit the desktop)" : "");
}

XenosVideoOptions& XenosPlayerVideoOptions() {
  return options;
}

bool RequestXenosDisplayMode(settings::DisplayMode mode) {
  return display_queue && display_queue->Request(mode);
}

void CloseXenosVideoOptions() {
  if (display_queue) display_queue->Close();
}

}  // namespace n3::recomp

extern "C" void sub_821A8030(PPCContext& ctx, std::uint8_t* base) {
  using namespace n3::recomp;
  const auto owner = ctx.r3.u32;
  __imp__sub_821A8030(ctx, base);
  auto layer = ReadWord(owner + 56);
  if (!IsOptionsPage(layer)) layer = 0;
  OpenXenosVideoRows(options, page, layer, MenuGuest(ctx, base));
}

extern "C" void sub_821A8B30(PPCContext& ctx, std::uint8_t* base) {
  using namespace n3::recomp;
  const auto layer = ctx.r3.u32;
  const auto event = ctx.r4.u32;
  if (event && ReadWord(event + 4) == 1100 && IsOptionsPage(layer)) {
    const auto subtype = ReadWord(event + 12);
    const auto control = ReadWord(ReadWord(event));
    const auto action = DispatchXenosVideoEvent(options, page, layer, control, subtype,
                                                MenuGuest(ctx, base));
    if (action == XenosVideoOptionsAction::SaveFailed) {
      REXLOG_ERROR("N3 Xenos options could not save the choice");
    }
    if (action == XenosVideoOptionsAction::ApplyFailed) {
      REXLOG_ERROR("N3 Xenos options saved the choice but could not apply it");
    }
    if (action != XenosVideoOptionsAction::Pass) {
      ctx.r3.u64 = 0;
      return;
    }
  }
  __imp__sub_821A8B30(ctx, base);
}

#include "recomp/xenos_video_options.h"

#include "xex_guard.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace n3::recomp {
namespace {

using settings::AntiAliasing;

// Xenos renders at whole multiples of 720p, so 1080p is a 2x render shown at 1080p.
// SSAA renders one multiple higher and lets the presenter reduce it.
struct Mode {
  settings::Resolution output;
  int scale;
  const char* label;
};
constexpr std::array<Mode, 4> kModes{{{{1280, 720}, 1, "720p"},
                                      {{1920, 1080}, 2, "1080p"},
                                      {{2560, 1440}, 2, "1440p"},
                                      {{3840, 2160}, 3, "4K"}}};
constexpr int kDefaultMode = 1;
constexpr int kFourKMode = 3;

// What a profile without a record starts with. The screen of a Steam Deck has
// 1280x800 pixels; both models name themselves to the kernel.
int FirstMode() {
#ifdef __linux__
  std::string product;
  std::ifstream("/sys/class/dmi/id/product_name") >> product;
  if (product == "Jupiter" || product == "Galileo") return 0;
#endif
  return kDefaultMode;
}
// The rows that show a value, in the order of VideoRow.
constexpr std::array<VideoRow, 7> kRows{VideoRow::Resolution, VideoRow::AntiAliasing,
                                        VideoRow::DisplayMode, VideoRow::Language,
                                        VideoRow::VSync,       VideoRow::Anisotropic,
                                        VideoRow::DrawDistance};
// The row's button and the TEXT that shows its value, indexed by VideoRow.
struct RowControls {
  std::uint32_t button;
  std::uint32_t value;
};
constexpr std::array<RowControls, 7> kControls{{{kResolutionButton, 0x03904008},
                                                {kAntiAliasingButton, 0x03904009},
                                                {kDisplayModeButton, 0x0390400A},
                                                {kLanguageButton, 0x0390400B},
                                                {kVSyncButton, 0x0390400C},
                                                {kAnisotropicButton, 0x0390400D},
                                                {kDrawDistanceButton, 0x0390400E}}};
// Indexed by AntiAliasing.
constexpr std::array<const char*, 3> kAaLabels{"Off", "FXAA", "SSAA"};

// The words of each language, indexed by settings::Language, in the bytes of the
// game's font (CP1252), as the staged text tables spell them. Language IDs are
// the ones XGetLanguage reports; any other reads as English.
struct LanguageWords {
  std::uint32_t id;
  const char* name;                    // its own, as the Language row shows it
  const char* english_font_name;       // and in a session whose font lacks its letters
  std::array<const char*, 2> display;  // indexed by DisplayMode
  std::array<const char*, 2> vsync;    // off, on
};
constexpr std::array<LanguageWords, 5> kLanguages{{
    {1, "English", "English", {"Fullscreen", "Windowed"}, {"Off", "On"}},
    {3, "Deutsch", "Deutsch", {"Vollbild", "Fenster"}, {"Aus", "Ein"}},
    {4, "Fran\xE7" "ais", "Francais", {"Plein \xE9" "cran", "Fen\xEAtr\xE9"}, {"D\xE9sactiv\xE9", "Activ\xE9"}},
    {5, "Espa\xF1ol", "Espanol", {"Pantalla completa", "Ventana"}, {"Desactivado", "Activado"}},
    {6, "Italiano", "Italiano", {"Schermo intero", "Finestra"}, {"Disattivato", "Attivato"}}}};

const LanguageWords& Words(settings::Language language) {
  return kLanguages[static_cast<std::size_t>(language)];
}

// The steps of the filter row, indexed by Anisotropic.
struct FilterStep {
  const char* label;
  int override_value;
};
constexpr std::array<FilterStep, 5> kFilters{
    {{"Off", -1}, {"2x", 2}, {"4x", 3}, {"8x", 4}, {"16x", 5}}};

// A step of a row that publishes a factor.
// The steps of the draw distance row, indexed by DrawDistance.
struct ScaleStep {
  const char* label;
  float scale;
};
constexpr std::array<ScaleStep, 3> kDistances{{{"1x", 1.0f}, {"1.5x", 1.5f}, {"2x", 2.0f}}};

// What each `anisotropic_override` value does; the plugin ignores the others.
const char* OverrideName(int value) {
  constexpr std::array<const char*, 6> kNames{"Off", "1x", "2x", "4x", "8x", "16x"};
  return value >= 0 && value < static_cast<int>(kNames.size()) ? kNames[value] : "Off";
}

// The two layers of the options screen: SN_Option2 holds the rows and
// SN_Option1 the bands to their left.
constexpr std::uint32_t kRowsClass = 0x03900000;
constexpr std::uint32_t kBandsClass = 0x03800000;
// Every control that one page shows and the other hides, as
// tools/native_options_resource.py declares them.
constexpr std::array<std::uint32_t, 27> kFirstPageRows{
    0x03905001, 0x03905002, 0x03905003, 0x03905004, 0x03905005, 0x03905006, 0x03905007,
    0x03905008, 0x0390500C, 0x0390500D,                          // backgrounds, contrast example
    0x03901001, 0x03901002, 0x03901003, 0x03901004, 0x03901005, 0x03901006, 0x03901007,
    kLanguageButton, kVideoButton,
    0x03906001, 0x03906002, 0x03906003, 0x03906004, 0x03906005, 0x03906006, 0x03906007,
    0x0390400B};
constexpr std::array<std::uint32_t, 15> kVideoPageRows{
    0x03905009, kResolutionButton,   0x03904008, 0x0390500A, kAntiAliasingButton,
    0x03904009, 0x0390500B,          kDisplayModeButton,     0x0390400A,
    0x0390500E, kVSyncButton,        0x0390400C, 0x0390500F, kAnisotropicButton,
    0x0390400D};
// Older menus have none of the draw distance controls.
constexpr std::array<std::uint32_t, 3> kDrawDistanceRow{0x03905010, kDrawDistanceButton, 0x0390400E};
constexpr std::array<std::uint32_t, 12> kFirstPageBands{
    0x03805001, 0x03805002, 0x03804001, 0x03805003, 0x03805004, 0x03804002,
    0x03805005, 0x03805006, 0x03804003, 0x03805009, 0x0380500A, 0x03804005};
constexpr std::array<std::uint32_t, 3> kVideoPageBands{0x0380500B, 0x0380500C, 0x03804006};

// The bits of a control's attribute (+68): it is drawn, and the focus skips it.
constexpr std::uint32_t kDrawn = 0x01;
constexpr std::uint32_t kNotFocused = 0x10;

// 4K has no supersampled step: its AA row stops at FXAA and shows SSAA as Off.
AntiAliasing Offered(int mode, AntiAliasing aa) {
  return mode == kFourKMode && aa == AntiAliasing::Ssaa ? AntiAliasing::Off : aa;
}

int Index(settings::Resolution resolution) {
  const auto found = std::find_if(kModes.begin(), kModes.end(),
                                  [&](const Mode& mode) { return mode.output == resolution; });
  return found == kModes.end() ? kDefaultMode : static_cast<int>(found - kModes.begin());
}

// The word offset bytes into a guest object; nothing when it cannot be read.
std::optional<std::uint32_t> Field(const GuestWordReader& read, std::uint32_t object,
                                   std::uint32_t offset) {
  if (!object || object > std::numeric_limits<std::uint32_t>::max() - offset - 3)
    return std::nullopt;
  return read(object + offset);
}

// Visits the children of a layer with their IDs. False unless the whole list is
// readable and returns to its head.
template <typename Visit>
bool ForEachChild(const GuestWordReader& read, std::uint32_t layer, Visit visit) {
  const auto sentinel = Field(read, layer, 36).value_or(0);
  if (!sentinel) return false;
  auto node = Field(read, sentinel, 0).value_or(0);
  for (int i = 0; i < 128 && node && node != sentinel; ++i) {
    const auto child = Field(read, node, 8).value_or(0);
    const auto id = Field(read, child, 8);
    if (!id) return false;
    visit(*id, child);
    node = Field(read, node, 0).value_or(0);
  }
  return node == sentinel;
}

// The controls of both pages in one opening of the screen.
struct PageControl {
  std::uint32_t id;
  std::uint32_t address;
  std::uint32_t attribute;
  // The bits it has while shown.
  std::uint32_t shown;
  bool video;
};
struct PageControls {
  std::vector<PageControl> all;
  std::uint32_t resolution = 0;  // where the Video page puts the focus
  std::uint32_t video = 0;       // and where leaving it puts it back
};

// False unless the layer holds exactly one of each of these controls.
bool BindLayer(const GuestWordReader& read, std::uint32_t layer,
               std::span<const std::uint32_t> first, std::span<const std::uint32_t> second,
               PageControls& controls) {
  std::vector<std::uint32_t> ids(first.begin(), first.end());
  ids.insert(ids.end(), second.begin(), second.end());
  std::vector<std::uint32_t> found(ids.size());
  bool twice = false;
  const bool whole = ForEachChild(read, layer, [&](std::uint32_t id, std::uint32_t child) {
    const auto at = std::find(ids.begin(), ids.end(), id);
    if (at == ids.end()) return;
    auto& address = found[static_cast<std::size_t>(at - ids.begin())];
    twice = twice || address != 0;
    address = child;
  });
  if (!whole || twice) return false;
  for (std::size_t i = 0; i < ids.size(); ++i) {
    const auto attribute = Field(read, found[i], 68);
    if (!attribute) return false;
    // Buttons and sliders are drawn and focusable; images and texts never focus.
    const auto family = ids[i] & 0xFFFFF000;
    const bool focusable = family == 0x03901000 || family == 0x03906000;
    controls.all.push_back({ids[i], found[i], *attribute,
                            focusable ? kDrawn : kDrawn | kNotFocused, i >= first.size()});
    if (ids[i] == kResolutionButton) controls.resolution = found[i];
    if (ids[i] == kVideoButton) controls.video = found[i];
  }
  return true;
}

// Nothing unless the layer is the options page and both layers are complete.
std::optional<PageControls> BindPages(const GuestWordReader& read, std::uint32_t layer) {
  if (Field(read, layer, 8) != kRowsClass) return std::nullopt;
  const auto owner = Field(read, layer, 176).value_or(0);
  if (Field(read, owner, 56) != layer) return std::nullopt;
  const auto bands = Field(read, owner, 52).value_or(0);
  if (Field(read, bands, 8) != kBandsClass) return std::nullopt;
  std::vector<std::uint32_t> video_rows(kVideoPageRows.begin(), kVideoPageRows.end());
  bool has_draw_distance = false;
  ForEachChild(read, layer, [&](std::uint32_t id, std::uint32_t) {
    has_draw_distance = has_draw_distance ||
                        std::find(kDrawDistanceRow.begin(), kDrawDistanceRow.end(), id) !=
                            kDrawDistanceRow.end();
  });
  if (has_draw_distance) {
    video_rows.insert(video_rows.end(), kDrawDistanceRow.begin(), kDrawDistanceRow.end());
  }
  PageControls controls;
  if (!BindLayer(read, layer, kFirstPageRows, video_rows, controls) ||
      !BindLayer(read, bands, kFirstPageBands, kVideoPageBands, controls))
    return std::nullopt;
  return controls;
}

// Both pages, ready to be swapped: complete, and every attribute writable, so
// that a swap never stops half way.
std::optional<PageControls> LinkPages(const XenosMenuGuest& guest, std::uint32_t layer) {
  auto controls = BindPages(guest.read, layer);
  if (!controls) return std::nullopt;
  for (const auto& entry : controls->all) {
    if (!guest.writable(entry.address + 68)) return std::nullopt;
  }
  return controls;
}

}  // namespace

std::uint32_t XenosLanguageId(settings::Language language) { return Words(language).id; }

int XenosAnisotropicOverride(settings::Anisotropic level) {
  return kFilters[static_cast<std::size_t>(level)].override_value;
}

std::uint32_t FindXenosOptionValue(std::uint32_t layer, VideoRow row,
                                   const GuestWordReader& read) {
  if (Field(read, layer, 8) != kRowsClass) return 0;
  const auto [button_id, value_id] = kControls[static_cast<std::size_t>(row)];
  int buttons = 0, values = 0;
  std::uint32_t value = 0;
  const bool whole = ForEachChild(read, layer, [&](std::uint32_t id, std::uint32_t child) {
    if (id == button_id) ++buttons;
    if (id == value_id) {
      ++values;
      value = child;
    }
  });
  return whole && buttons == 1 && values == 1 ? value : 0;
}

std::uint32_t FindXenosResolutionValue(std::uint32_t layer, const GuestWordReader& read) {
  return FindXenosOptionValue(layer, VideoRow::Resolution, read);
}

std::string Utf8Path(const std::filesystem::path& path) {
  const auto utf8 = path.u8string();
  return std::string(utf8.begin(), utf8.end());
}

bool CheckXenosGameRoot(const std::filesystem::path& root, std::string_view expected,
                        std::string& error) {
  std::error_code code;
  // Linux mounts the original through a symbolic link, which the hash check refuses.
  const auto xex = std::filesystem::canonical(root / "default.xex", code);
  if (code) {
    error = "N3 cannot find the game: " + Utf8Path(root / "default.xex") +
            " is missing. Put the prepared game data in " + Utf8Path(root) + ".";
    return false;
  }
  std::string reason;
  if (!n3::VerifyFileSha256(xex, expected, reason)) {
    error = "N3 cannot use " + Utf8Path(root / "default.xex") + ": " + reason;
    return false;
  }
  return true;
}

std::optional<std::string_view> XenosSwapEffect(settings::AntiAliasing aa, bool from_command_line) {
  if (from_command_line) return std::nullopt;
  return aa == AntiAliasing::Fxaa ? "fxaa_extreme" : "none";
}

int XenosVideoOptions::Load(const std::filesystem::path& profile,
                            std::optional<settings::DisplayMode> forced) {
  std::error_code error;
  std::filesystem::create_directories(profile, error);
  if (error || !lock_.Acquire(profile)) return 0;

  std::vector<settings::Resolution> outputs;
  for (const auto& mode : kModes) outputs.push_back(mode.output);
  journal_ = std::make_unique<settings::FileRestartJournal>(profile, outputs);
  saved_ = {FirstMode()};
  unread_ = !ReadSaved();
  active_ = saved_;
  forced_ = forced;
  applied_ = ActiveDisplayMode();
  PublishDrawDistance();
  Open();
  return kModes[active_.mode].scale + (active_.aa == AntiAliasing::Ssaa ? 1 : 0);
}

bool XenosVideoOptions::ReadSaved() {
  const auto read = journal_->LoadStable();
  if (read.status == settings::JournalStatus::IoError) return false;
  // An absent or corrupt record holds no choice to keep.
  if (read.resolution) {
    saved_ = {Index(*read.resolution), read.aa,    read.display_mode,
              read.language,           read.vsync, read.anisotropic,
              read.draw_distance};
    PublishDrawDistance();
  }
  return true;
}

void XenosVideoOptions::PublishDrawDistance() const {
  published_draw_distance.store(kDistances[static_cast<std::size_t>(saved_.distance)].scale,
                                std::memory_order_relaxed);
}

settings::Resolution XenosVideoOptions::ActiveOutput() const {
  return kModes[active_.mode].output;
}

settings::AntiAliasing XenosVideoOptions::ActiveAA() const {
  return active_.aa;
}

settings::DisplayMode XenosVideoOptions::ActiveDisplayMode() const {
  return forced_.value_or(active_.display);
}

settings::Language XenosVideoOptions::ActiveLanguage() const {
  const auto found = std::find_if(kLanguages.begin(), kLanguages.end(),
                                  [&](const LanguageWords& entry) { return entry.id == language_; });
  return found == kLanguages.end()
             ? settings::Language::English
             : static_cast<settings::Language>(found - kLanguages.begin());
}

void XenosVideoOptions::Open() {
  draft_ = saved_;
  editing_.reset();
  failed_.reset();
}

bool XenosVideoOptions::Held(VideoRow row) const {
  switch (row) {
    case VideoRow::DisplayMode:
      return forced_.has_value();
    case VideoRow::Language:
      return held_language_;
    case VideoRow::VSync:
      return held_vsync_.has_value();
    case VideoRow::Anisotropic:
      return held_anisotropic_.has_value();
    default:
      return false;
  }
}

bool XenosVideoOptions::Pending(VideoRow row) const {
  if (Held(row)) return false;
  switch (row) {
    case VideoRow::DisplayMode:
      return saved_.display != applied_;
    case VideoRow::VSync:
      return applied_vsync_ != saved_.vsync;
    case VideoRow::Anisotropic:
      return applied_anisotropic_ != saved_.anisotropic;
    default:
      return false;
  }
}

std::string XenosVideoOptions::Value(VideoRow row) const {
  const auto& words = Words(ActiveLanguage());
  switch (row) {
    case VideoRow::Resolution:
      return kModes[draft_.mode].label;
    case VideoRow::AntiAliasing:
      return kAaLabels[static_cast<std::size_t>(Offered(draft_.mode, draft_.aa))];
    case VideoRow::DisplayMode:
      return words.display[static_cast<std::size_t>(forced_.value_or(draft_.display))];
    case VideoRow::Language: {
      // The English session's font has no ç or ñ.
      const auto& shown = Words(held_language_ ? ActiveLanguage() : draft_.language);
      return ActiveLanguage() == settings::Language::English ? shown.english_font_name
                                                             : shown.name;
    }
    case VideoRow::VSync:
      return words.vsync[held_vsync_.value_or(draft_.vsync)];
    case VideoRow::Anisotropic:
      return held_anisotropic_ ? OverrideName(*held_anisotropic_)
                               : kFilters[static_cast<std::size_t>(draft_.anisotropic)].label;
    case VideoRow::DrawDistance:
      return kDistances[static_cast<std::size_t>(draft_.distance)].label;
  }
  return {};
}

std::string XenosVideoOptions::Label(VideoRow row) const {
  std::string label = Value(row);
  if (failed_ == row) return label + " !";
  switch (row) {
    case VideoRow::Resolution:
      return draft_.mode == saved_.mode && saved_.mode != active_.mode ? label + " *" : label;
    case VideoRow::AntiAliasing:
      return Offered(draft_.mode, draft_.aa) == saved_.aa && saved_.aa != active_.aa ? label + " *"
                                                                                     : label;
    case VideoRow::Language:
      return !held_language_ && draft_.language == saved_.language &&
                     saved_.language != ActiveLanguage()
                 ? label + " *"
                 : label;
    // The other rows apply at once, so they never wait for a restart. The mark
    // stays for as long as the saved value is not in effect.
    case VideoRow::DisplayMode:
      return Pending(row) && draft_.display == saved_.display ? label + " !" : label;
    case VideoRow::VSync:
      return Pending(row) && draft_.vsync == saved_.vsync ? label + " !" : label;
    case VideoRow::Anisotropic:
      return Pending(row) && draft_.anisotropic == saved_.anisotropic ? label + " !" : label;
    case VideoRow::DrawDistance:
      break;
  }
  return label;
}

bool XenosVideoOptions::IsShown(VideoRow row) const {
  return shown_[static_cast<std::size_t>(row)] == Label(row);
}

void XenosVideoOptions::SetShown(VideoRow row, bool written) {
  auto& shown = shown_[static_cast<std::size_t>(row)];
  if (written) {
    shown = Label(row);
  } else {
    shown.reset();
  }
}

XenosVideoOptionsAction XenosVideoOptions::Handle(std::uint32_t control, std::uint32_t subtype) {
  using Action = XenosVideoOptionsAction;
  if (subtype == 1 || subtype == 6 || subtype == 7) {
    Open();
    return Action::Pass;
  }
  const auto row = VideoRowOf(control);
  const auto event = DecodeVideoEvent(control, subtype);
  if (!row || (!event && subtype != 0)) return Action::Pass;
  // The command line holds this value: its row neither edits nor saves.
  if (Held(*row)) return Action::Consume;
  if (event) {
    // One row is edited at a time, starting from the saved choices.
    if (editing_ != event->row) Open();
    editing_ = event->row;
    failed_.reset();
    const int step = event->direction == ResolutionDirection::Next ? 1 : -1;
    // The next value of a list, without going round.
    const auto stepped = [&](auto value, auto last) {
      return static_cast<decltype(value)>(
          std::clamp(static_cast<int>(value) + step, 0, static_cast<int>(last)));
    };
    switch (event->row) {
      case VideoRow::Resolution:
        draft_.mode = stepped(draft_.mode, kModes.size() - 1);
        break;
      case VideoRow::AntiAliasing:
        draft_.aa = stepped(Offered(draft_.mode, draft_.aa),
                            draft_.mode == kFourKMode ? AntiAliasing::Fxaa : AntiAliasing::Ssaa);
        break;
      case VideoRow::DisplayMode:
        draft_.display = stepped(draft_.display, settings::DisplayMode::Windowed);
        break;
      case VideoRow::Language:
        draft_.language = stepped(draft_.language, settings::Language::Italian);
        break;
      case VideoRow::VSync:
        draft_.vsync = step > 0;
        break;
      case VideoRow::Anisotropic:
        draft_.anisotropic = stepped(draft_.anisotropic, settings::Anisotropic::X16);
        break;
      case VideoRow::DrawDistance:
        draft_.distance = stepped(draft_.distance, settings::DrawDistance::X2);
        break;
    }
    return Action::Consume;
  }
  Choice accepted = draft_;
  accepted.aa = Offered(draft_.mode, draft_.aa);
  const bool changed = editing_ == row && accepted != saved_;
  // saved_ may not be what an unread record holds, so this accept only reads it:
  // nothing is written or applied from what was on screen. Whatever was chosen
  // over those values is dropped.
  if (unread_) {
    const auto warned = failed_;
    unread_ = !ReadSaved();
    Open();
    if (!changed) {
      // Still unreadable, so a failed write stays unconfirmed.
      if (unread_) failed_ = warned;
      return Action::Consume;
    }
    failed_ = row;
    return Action::SaveFailed;
  }
  if (!changed) {
    // A value that is not in effect is asked for again by accept on its row, and
    // only there. There is nothing to write, so the other rows keep their drafts.
    if (!Pending(*row)) return Action::Consume;
    if (!Apply(*row)) return Action::ApplyFailed;
    if (failed_ == row) failed_.reset();
    return Action::Consume;
  }
  const Choice previous = saved_;
  const bool saved = save_(*journal_, kModes[accepted.mode].output, accepted.aa, accepted.display,
                           accepted.language, accepted.vsync, accepted.anisotropic,
                           accepted.distance, settings::MinimapSize::X100);
  if (saved) {
    saved_ = accepted;
    PublishDrawDistance();
  } else {
    // The atomic rename can succeed before a directory sync fails.
    unread_ = !ReadSaved();
  }
  Open();
  if (!saved) failed_ = row;
  // What this accept put in the record takes effect, also when the save then
  // failed. A value that was already pending waits for its own row.
  bool applied = true;
  if (saved_.display != previous.display) applied = Apply(VideoRow::DisplayMode) && applied;
  if (saved_.vsync != previous.vsync) applied = Apply(VideoRow::VSync) && applied;
  if (saved_.anisotropic != previous.anisotropic)
    applied = Apply(VideoRow::Anisotropic) && applied;
  if (!saved) return Action::SaveFailed;
  return applied ? Action::Consume : Action::ApplyFailed;
}

bool XenosVideoOptions::Apply(VideoRow row) {
  if (!Pending(row)) return true;
  switch (row) {
    case VideoRow::DisplayMode:
      if (!request_ || !request_(saved_.display)) return false;
      applied_ = saved_.display;
      break;
    case VideoRow::VSync:
      if (!request_vsync_ || !request_vsync_(saved_.vsync)) return false;
      applied_vsync_ = saved_.vsync;
      break;
    case VideoRow::Anisotropic:
      if (!request_anisotropic_ || !request_anisotropic_(saved_.anisotropic)) return false;
      applied_anisotropic_ = saved_.anisotropic;
      break;
    default:
      break;
  }
  return true;
}

bool XenosVideoOptions::ApplySaved(VideoRow row) {
  // Whatever the SDK holds by now, the saved choice is written over it.
  if (row == VideoRow::VSync) applied_vsync_.reset();
  if (row == VideoRow::Anisotropic) applied_anisotropic_.reset();
  return Apply(row);
}

void SettleXenosLanguage(XenosVideoOptions& options, const XenosLanguageOption& language) {
  if (language.forced()) {
    options.HoldLanguage();
  } else {
    language.use_saved(XenosLanguageId(options.SavedLanguage()));
  }
  options.SetLanguage(language.active());
}

bool SettleXenosVSync(XenosVideoOptions& options, XenosBackend backend,
                      const XenosTearingOptions& tearing) {
  constexpr std::string_view kTearing = "gpu.present_allow_tearing";
  constexpr std::string_view kD3d12 = "gpu.d3d12.allow_tearing";
  constexpr std::string_view kImmediate = "gpu.vulkan.allow_present_mode_immediate";
  constexpr std::string_view kMailbox = "gpu.vulkan.allow_present_mode_mailbox";
  constexpr std::string_view kRelaxed = "gpu.vulkan.allow_present_mode_fifo_relaxed";
  const bool d3d12 = backend == XenosBackend::D3D12;
  const bool held =
      tearing.from_command_line(kTearing) ||
      (d3d12 ? tearing.from_command_line(kD3d12)
             : tearing.from_command_line(kImmediate) || tearing.from_command_line(kMailbox) ||
                   tearing.from_command_line(kRelaxed));
  if (held) {
    // Nothing is written, so the permissions not given keep the SDK's defaults.
    // Of the Vulkan modes only immediate and relaxed FIFO can tear.
    const bool backend_tears =
        d3d12 ? tearing.get(kD3d12) : tearing.get(kImmediate) || tearing.get(kRelaxed);
    options.HoldVSync(!(tearing.get(kTearing) && backend_tears));
    return true;
  }
  options.SetVSyncRequest([set = tearing.set](bool vsync) { return set(!vsync); });
  return options.ApplySaved(VideoRow::VSync);
}

bool SettleXenosAnisotropic(XenosVideoOptions& options, const XenosFilterOption& filter) {
  if (filter.from_command_line()) {
    options.HoldAnisotropic(filter.get());
    return true;
  }
  options.SetAnisotropicRequest([set = filter.set](settings::Anisotropic level) {
    return set(XenosAnisotropicOverride(level));
  });
  return options.ApplySaved(VideoRow::Anisotropic);
}

void OpenXenosVideoRows(XenosVideoOptions& options, XenosOptionsPage& page, std::uint32_t layer,
                        const XenosMenuGuest& guest) {
  // A new screen starts on its first page, as the resource declares it.
  page = {};
  page.bound = LinkPages(guest, layer).has_value();
  if (!page.bound)
    guest.warn("N3 Xenos options could not bind both pages; Video stays hidden");
  options.Open();
  for (const auto row : kRows) {
    // A text left unwritten holds its row back: nothing is edited unseen.
    const auto text = page.bound ? FindXenosOptionValue(layer, row, guest.read) : 0;
    options.SetShown(row, text && guest.show(text, options.Label(row)));
  }
}

XenosVideoOptionsAction DispatchXenosVideoEvent(XenosVideoOptions& options, XenosOptionsPage& page,
                                                std::uint32_t layer, std::uint32_t control,
                                                std::uint32_t subtype,
                                                const XenosMenuGuest& guest) {
  using Action = XenosVideoOptionsAction;
  std::array<std::uint32_t, kRows.size()> texts{};
  for (std::size_t i = 0; i < kRows.size(); ++i)
    texts[i] = FindXenosOptionValue(layer, kRows[i], guest.read);
  const auto stale = [&](std::size_t i) { return texts[i] && !options.IsShown(kRows[i]); };
  const bool linked = LinkPages(guest, layer).has_value();
  const auto repaint = [&] {
    if (!linked) return;
    for (std::size_t i = 0; i < kRows.size(); ++i) {
      if (stale(i)) options.SetShown(kRows[i], guest.show(texts[i], options.Label(kRows[i])));
    }
  };
  // Shows one page and hides the other, then focuses a button of the one shown.
  // The controls are looked up again, so no address outlives an event.
  const auto turn = [&](bool video) {
    if (!page.bound) return false;
    // Linked again after the texts were written, right before the first write.
    const auto controls = LinkPages(guest, layer);
    if (!controls) {
      guest.warn("N3 Xenos options lost a control of the pages");
      return false;
    }
    for (const auto& entry : controls->all) {
      std::uint32_t attribute;
      if (entry.video == video) {
        // Our controls look as their type does; the game's, as it left them.
        attribute = (entry.attribute & ~(kDrawn | kNotFocused)) |
                    (video ? entry.shown : page.first_bits.at(entry.id));
      } else {
        if (video) page.first_bits[entry.id] = entry.attribute & (kDrawn | kNotFocused);
        attribute = (entry.attribute & ~kDrawn) | kNotFocused;
      }
      guest.write(entry.address + 68, attribute);
    }
    page.video = video;
    guest.focus(video ? controls->resolution : controls->video);
    return true;
  };

  // B leaves the Video page, not the screen: the game never sees it.
  if (page.video && subtype == 1) {
    options.Handle(control, subtype);  // drops the draft
    repaint();
    // Never the game's, even when the first page cannot be restored: from here
    // it would save and leave the screen. A later B tries again.
    if (turn(false)) guest.sound(XenosSound::Back);
    return Action::Consume;
  }
  if (!page.video && control == kVideoButton && (subtype == 0 || subtype == 8 || subtype == 9)) {
    repaint();
    if (subtype == 0 && turn(true)) guest.sound(XenosSound::Move);
    return Action::Consume;
  }

  // A row button needs its own row; any other event needs one of them.
  const auto row = VideoRowOf(control);
  const bool bound = row ? texts[static_cast<std::size_t>(*row)] != 0
                         : std::any_of(texts.begin(), texts.end(),
                                       [](std::uint32_t text) { return text != 0; });
  if (!bound) return Action::Pass;

  // Accept and the arrows act on the value the player reads.
  const bool press = row && (subtype == 0 || DecodeVideoEvent(control, subtype));
  const auto pressed = row.value_or(VideoRow::Resolution);
  const auto value = options.Value(pressed);
  // Resolution and AA can change each other, as at 4K, so both must be readable
  // to press either. Every other row only needs its own text.
  const bool paired = pressed == VideoRow::Resolution || pressed == VideoRow::AntiAliasing;
  const bool unreadable =
      paired ? stale(0) || stale(1) : stale(static_cast<std::size_t>(pressed));
  const auto action =
      press && unreadable ? Action::Consume : options.Handle(control, subtype);
  repaint();
  // Arrows only: a failed save also changes the value, by dropping the draft.
  if (press && subtype != 0 && options.Value(pressed) != value && options.IsShown(pressed)) {
    guest.sound(XenosSound::Move);
  }
  return action;
}

int LoadXenosVideoOptions(XenosVideoOptions& options, const std::filesystem::path& profile,
                          const FullscreenOption& fullscreen) {
  // Ask where the value came from before writing it: a write loses that.
  std::optional<settings::DisplayMode> forced;
  if (fullscreen.from_command_line()) {
    forced = fullscreen.get() ? settings::DisplayMode::Fullscreen
                              : settings::DisplayMode::Windowed;
  }
  const int draw_scale = options.Load(profile, forced);
  if (draw_scale && !forced) {
    fullscreen.set(options.ActiveDisplayMode() == settings::DisplayMode::Fullscreen);
  }
  return draw_scale;
}

UiDisplayModeQueue::UiDisplayModeQueue(Post post, Apply apply)
    : post_(std::move(post)), state_(std::make_shared<State>(std::move(apply))) {}

bool UiDisplayModeQueue::Request(settings::DisplayMode mode) {
  if (state_->closed) return false;
  return post_([state = state_, mode] {
    if (!state->closed) state->apply(mode);
  });
}

void UiDisplayModeQueue::Close() {
  state_->closed = true;
}
}  // namespace n3::recomp

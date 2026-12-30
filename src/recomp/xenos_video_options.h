#pragma once

#include "recomp/native_option_event.h"
#include "settings/file_restart_journal.h"
#include "settings/resolution_profile_lock.h"

#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace n3::recomp {

// Nothing when the guest address cannot be read.
using GuestWordReader = std::function<std::optional<std::uint32_t>(std::uint32_t)>;
// Writes a word at an address the reader could read.
using GuestWordWriter = std::function<void(std::uint32_t, std::uint32_t)>;
// Whether a guest word can be written.
using GuestWordCheck = std::function<bool(std::uint32_t)>;
// The TEXT control that shows a row's value. Zero unless the layer is the
// options page, its child list is whole and readable and it holds exactly one
// button and one value for that row.
std::uint32_t FindXenosOptionValue(std::uint32_t layer, VideoRow row, const GuestWordReader& read);
std::uint32_t FindXenosResolutionValue(std::uint32_t layer, const GuestWordReader& read);

// True when the folder holds the XEX with the `expected` SHA-256, following the
// links the bootstrap may have made. Otherwise `error` says what to do.
bool CheckXenosGameRoot(const std::filesystem::path& root, std::string_view expected,
                        std::string& error);
// A path as UTF-8 text, for messages and the log.
std::string Utf8Path(const std::filesystem::path& path);

// The swap_post_effect the host writes for the profile's AA, or nothing when the
// command line already chose one. SSAA is draw scale, so it needs no effect.
std::optional<std::string_view> XenosSwapEffect(settings::AntiAliasing aa, bool from_command_line);

enum class XenosVideoOptionsAction { Pass, Consume, SaveFailed, ApplyFailed };

// Asks the window for a display mode. True when the request was accepted.
using RequestDisplayMode = std::function<bool(settings::DisplayMode)>;
// Puts the presentation policy or the filter into effect. True when it was taken.
using RequestVSync = std::function<bool(bool)>;
using RequestAnisotropic = std::function<bool(settings::Anisotropic)>;

// The XLanguage ID of a saved language, as XGetLanguage reports it.
std::uint32_t XenosLanguageId(settings::Language language);
// The `anisotropic_override` value of a step of the filter row; -1 forces nothing.
int XenosAnisotropicOverride(settings::Anisotropic level);

class XenosVideoOptions {
 public:
  // The writer of the accepted choices; tests replace it to report a late failure.
  using Save = std::function<bool(settings::FileRestartJournal&, settings::Resolution,
                                  settings::AntiAliasing, settings::DisplayMode, settings::Language,
                                  bool, settings::Anisotropic, settings::DrawDistance,
                                  settings::MinimapSize)>;
  explicit XenosVideoOptions(Save save = [](settings::FileRestartJournal& journal,
                                            settings::Resolution output, settings::AntiAliasing aa,
                                            settings::DisplayMode mode, settings::Language language,
                                            bool vsync, settings::Anisotropic anisotropic,
                                            settings::DrawDistance distance,
                                            settings::MinimapSize minimap) {
    return journal.SaveStableVideo(output, aa, mode, language, vsync, anisotropic, distance,
                                   minimap);
  }) : save_(std::move(save)) {}

  // Returns the integer draw scale, one step higher with SSAA, or zero when the
  // profile cannot be opened. `forced` is the display mode the command line holds
  // for this run: its row then shows it and can neither edit nor request it.
  int Load(const std::filesystem::path& profile,
           std::optional<settings::DisplayMode> forced = std::nullopt);
  // Whether Load failed because another copy of the game has the profile.
  bool ProfileInUse() const { return lock_.held(); }
  // How an accepted mode reaches the window; without it every request is refused.
  void SetDisplayModeRequest(RequestDisplayMode request) { request_ = std::move(request); }
  // The language the game runs in: of the text this host writes, and what the
  // saved one is compared with.
  void SetLanguage(std::uint32_t language) { language_ = language; }
  settings::Language ActiveLanguage() const;
  // The one to boot in when the command line does not hold the language.
  settings::Language SavedLanguage() const { return saved_.language; }
  // How an accepted VSync or filter takes effect; without it every request is refused.
  void SetVSyncRequest(RequestVSync request) { request_vsync_ = std::move(request); }
  void SetAnisotropicRequest(RequestAnisotropic request) {
    request_anisotropic_ = std::move(request);
  }
  // The command line holds these for the whole run: their rows show the value in
  // effect and neither edit, save nor apply it.
  void HoldLanguage() { held_language_ = true; }
  void HoldVSync(bool effective) { held_vsync_ = effective; }
  // The value as `anisotropic_override` reads it.
  void HoldAnisotropic(int value) { held_anisotropic_ = value; }
  // Puts the saved VSync or filter into effect at boot. False when it was not
  // taken; its row then says so and accept asks again.
  bool ApplySaved(VideoRow row);
  // The mode the game boots in: the forced one, else the saved one.
  settings::DisplayMode ActiveDisplayMode() const;
  // The pair chosen at load; a later choice applies after a restart.
  settings::Resolution ActiveOutput() const;
  settings::AntiAliasing ActiveAA() const;
  void Open();
  std::string Label(VideoRow row = VideoRow::Resolution) const;
  // The row's value alone, without the failure and restart marks of its label.
  std::string Value(VideoRow row) const;
  XenosVideoOptionsAction Handle(std::uint32_t control, std::uint32_t subtype);
  // Whether the open screen's text for the row shows its current label.
  bool IsShown(VideoRow row) const;
  // Records what a write left in the row's text: the current label, or nothing
  // known when it failed.
  void SetShown(VideoRow row, bool written);

 private:
  struct Choice {
    int mode = 0;
    settings::AntiAliasing aa = settings::AntiAliasing::Off;
    settings::DisplayMode display = settings::DisplayMode::Fullscreen;
    settings::Language language = settings::Language::English;
    bool vsync = true;
    settings::Anisotropic anisotropic = settings::Anisotropic::X4;
    settings::DrawDistance distance = settings::DrawDistance::X1;
    bool operator==(const Choice&) const = default;
  };

  // Takes the saved choices from the record. False when it cannot be read.
  bool ReadSaved();
  // The command line holds the row's value.
  bool Held(VideoRow row) const;
  // The saved display mode, VSync or filter is not in effect: it was refused, or
  // the record could only be read after boot.
  bool Pending(VideoRow row) const;
  // Publishes the saved draw distance for the renderer.
  void PublishDrawDistance() const;
  // False when a pending value was asked for and refused.
  bool Apply(VideoRow row);

  settings::ResolutionProfileLock lock_;
  std::unique_ptr<settings::FileRestartJournal> journal_;
  Choice active_;
  Choice saved_;
  // The record could not be read, so saved_ may not be what it holds.
  bool unread_ = false;
  // Keeps the saved AA while a 4K candidate shows it as Off.
  Choice draft_;
  std::optional<VideoRow> editing_;
  std::optional<VideoRow> failed_;
  // Per row, the label last written into the open screen's text.
  std::array<std::optional<std::string>, 7> shown_;
  Save save_;
  std::optional<settings::DisplayMode> forced_;
  std::uint32_t language_ = 1;  // English.
  RequestDisplayMode request_;
  // The mode the window has, or was last asked for.
  settings::DisplayMode applied_ = settings::DisplayMode::Fullscreen;
  bool held_language_ = false;
  std::optional<bool> held_vsync_;
  std::optional<int> held_anisotropic_;
  RequestVSync request_vsync_;
  RequestAnisotropic request_anisotropic_;
  // What was last put into effect; nothing until something was.
  std::optional<bool> applied_vsync_;
  std::optional<settings::Anisotropic> applied_anisotropic_;
};

// The language of this run, as the host reads and sets it.
struct XenosLanguageOption {
  std::function<std::optional<std::uint32_t>()> forced;  // by the command line
  std::function<void(std::uint32_t)> use_saved;
  std::function<std::uint32_t()> active;
};
// After Load: boots the game in the saved language unless the command line holds
// one, and writes the host's text in the language it ends up with.
void SettleXenosLanguage(XenosVideoOptions& options, const XenosLanguageOption& language);

enum class XenosBackend { D3D12, Vulkan };
// The presentation permissions of this run, by their option names.
struct XenosTearingOptions {
  std::function<bool(std::string_view)> from_command_line;
  std::function<bool(std::string_view)> get;
  std::function<bool(bool)> set;  // gpu.present_allow_tearing
};
// After Load and before the presentation exists. A permission of the active
// backend on the command line holds the row, which then shows what that permits.
bool SettleXenosVSync(XenosVideoOptions& options, XenosBackend backend,
                      const XenosTearingOptions& tearing);

// The `anisotropic_override` option, which exists once the plugin is loaded.
struct XenosFilterOption {
  std::function<bool()> from_command_line;
  std::function<int()> get;
  std::function<bool(int)> set;
};
bool SettleXenosAnisotropic(XenosVideoOptions& options, const XenosFilterOption& filter);

// The `fullscreen` option of this run, as the host reads and writes it.
struct FullscreenOption {
  std::function<bool()> from_command_line;
  std::function<bool()> get;
  std::function<bool(bool)> set;
};

// Loads the profile before the window exists and settles the mode it opens in.
// A command line value holds the run, whatever it is; otherwise the saved mode
// is written to the option. Returns what Load returns.
int LoadXenosVideoOptions(XenosVideoOptions& options, const std::filesystem::path& profile,
                          const FullscreenOption& fullscreen);

// Carries accepted modes from the guest thread to the UI thread, in order and
// without waiting for it.
class UiDisplayModeQueue {
 public:
  // False when the UI thread takes no more work.
  using Post = std::function<bool(std::function<void()>)>;
  // Runs on the UI thread.
  using Apply = std::function<void(settings::DisplayMode)>;
  UiDisplayModeQueue(Post post, Apply apply);
  // False when the request could not be queued.
  bool Request(settings::DisplayMode mode);
  // Called on the UI thread before the window goes away: what is still queued
  // does nothing, and no more work is queued.
  void Close();

 private:
  // The queued work holds this, so it never reaches back into this object.
  struct State {
    Apply apply;
    std::atomic<bool> closed{false};
  };
  Post post_;
  std::shared_ptr<State> state_;
};
// Writes a label into one row's value text; false when it could not.
using ShowXenosLabel = std::function<bool(std::uint32_t text, const std::string& label)>;

// Runs a guest call on a hook's context as FunctionDispatcher::ExecuteTrap does.
// A synchronous reentry, such as an APC, starts from the thread context's r1, so
// a call on a copy would let it write over the call's live frames. The pad is the
// one Execute leaves below the caller. The registers are restored afterwards, and
// the float mode through the host so that its cached value stays true.
template <typename Context, typename Call>
void CallGuestInPlace(Context& context, Call call) {
  const Context saved = context;
  context.r1.u64 -= 64 + 112;
  call(context);
  context = saved;
  context.fpscr.RestoreGuestBits(saved.fpscr.csr);
}

// What one opening of the options screen knows. It holds no guest address.
struct XenosOptionsPage {
  // Every control of both pages was there, and writable, when it opened.
  bool bound = false;
  // The Video page is the one on screen.
  bool video = false;
  // By control ID, the visibility and focus bits the first page's controls had
  // when Video hid them: the game sets some itself, so they are given back.
  std::map<std::uint32_t, std::uint32_t> first_bits;
};

// The sounds of the original menu.
enum class XenosSound { Move, Back };

// The guest as the options screen is driven; tests replace it.
struct XenosMenuGuest {
  GuestWordReader read;
  GuestWordWriter write;
  GuestWordCheck writable;  // whether `write` can take that address
  ShowXenosLabel show;
  std::function<void(XenosSound)> sound;
  std::function<void(std::uint32_t)> focus;  // a control, as sub_821CB2C8 takes it
  std::function<void(std::string_view)> warn;
};

// Starts a new options screen on its first page and writes the rows. The pages
// are linked when every control of both is there and its attribute can be
// written; without that nothing in the guest is written, and it warns once.
void OpenXenosVideoRows(XenosVideoOptions& options, XenosOptionsPage& page, std::uint32_t layer,
                        const XenosMenuGuest& guest);

// Routes a native option event of the options layer and writes the rows whose
// text does not show their label. Events of a row the layer does not hold pass
// untouched. A press only writes the texts while a value it could change is out
// of date, since the player must never edit or save from a value they cannot
// read: resolution and AA need both of theirs, every other row only its own.
// The move sound plays once when an arrow changes the value its own row shows.
// Accept on the Video entry shows the second page; B there returns to the first
// one and never reaches the game, even when the first one cannot be restored.
// Neither texts nor attributes are written while the pages are not linked.
XenosVideoOptionsAction DispatchXenosVideoEvent(XenosVideoOptions& options, XenosOptionsPage& page,
                                                std::uint32_t layer, std::uint32_t control,
                                                std::uint32_t subtype, const XenosMenuGuest& guest);

}  // namespace n3::recomp

#include "block_replace.h"
#include "deny_read.h"
#include "recomp/xenos_video_options.h"

#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using n3::recomp::VideoRow;
using n3::settings::DisplayMode;
using n3::recomp::XenosVideoOptions;
using n3::recomp::XenosVideoOptionsAction;
using n3::settings::Anisotropic;
using n3::settings::AntiAliasing;
using n3::settings::Language;
using n3::settings::Resolution;
using n3::recomp::XenosBackend;
using n3::recomp::XenosMenuGuest;
using n3::recomp::XenosOptionsPage;
using n3::recomp::XenosSound;

void Check(bool result, const std::string& message) {
  if (!result) throw std::runtime_error(message);
}

void Put(const fs::path& path, const std::string& text) {
  std::ofstream(path, std::ios::binary) << text;
}

std::string Get(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Both row labels.
bool Shows(const XenosVideoOptions& options, const char* resolution, const char* aa) {
  return options.Label() == resolution && options.Label(VideoRow::Resolution) == resolution &&
         options.Label(VideoRow::AntiAliasing) == aa;
}

constexpr std::uint32_t kResolutionButton = 0x03901008, kAaButton = 0x03901009;
constexpr std::uint32_t kResolutionText = 0x03904008, kAaText = 0x03904009;
constexpr std::uint32_t kContrastButton = 0x03901007;
constexpr std::uint32_t kAccept = 0, kBack = 1, kFocus = 5, kLeft = 8, kRight = 9;

// A guest options layer at kLayer whose child list holds controls with these
// IDs, in order. The control with ids[i] is at Control(i).
constexpr std::uint32_t kLayer = 0x2000, kList = 0x3000;
constexpr std::uint32_t Node(std::size_t i) { return 0x4000 + 16 * static_cast<std::uint32_t>(i); }
constexpr std::uint32_t Control(std::size_t i) { return 0x5000 + 16 * static_cast<std::uint32_t>(i); }

struct GuestTree {
  std::unordered_map<std::uint32_t, std::uint32_t> words;
  GuestTree(const std::vector<std::uint32_t>& ids) {
    words = {{kLayer + 8, 0x03900000}, {kLayer + 36, kList}, {kList, kList}};
    auto previous = kList;
    for (std::size_t i = 0; i < ids.size(); ++i) {
      words[previous] = Node(i);
      words[Node(i)] = kList;
      words[Node(i) + 8] = Control(i);
      words[Control(i) + 8] = ids[i];
      previous = Node(i);
    }
  }
  n3::recomp::GuestWordReader Reader() const {
    return [this](std::uint32_t address) -> std::optional<std::uint32_t> {
      const auto found = words.find(address);
      if (found == words.end()) return std::nullopt;
      return found->second;
    };
  }
};

// The children of SN_Option2 and SN_Option1 in ADDITEM order, as the prepared
// resource declares them (tools/native_options_resource.py).
const std::vector<std::uint32_t> kRowObjects{
    0x03905001, 0x03905002, 0x03905003, 0x03905004, 0x03905005, 0x03905006, 0x03905008,
    0x03901001, 0x03901002, 0x03901003, 0x03901004, 0x03901005, 0x03901006, 0x03901007,
    0x03906001, 0x03906002, 0x03906003, 0x03906004, 0x03906005, 0x03906006, 0x03905007,
    0x03906007, 0x0390500C, 0x0390100B, 0x0390400B, 0x0390500D, 0x0390100C, 0x03905009,
    0x03901008, 0x03904008, 0x0390500A, 0x03901009, 0x03904009, 0x0390500B, 0x0390100A,
    0x0390400A, 0x0390500E, 0x0390100D, 0x0390400C, 0x0390500F, 0x0390100E, 0x0390400D,
    0x03905010, 0x0390100F, 0x0390400E};
const std::vector<std::uint32_t> kBandObjects{
    0x03805001, 0x03805002, 0x03804001, 0x03805003, 0x03805004, 0x03804002, 0x03805005,
    0x03805006, 0x03804003, 0x03805009, 0x0380500A, 0x03804005, 0x0380500B, 0x0380500C,
    0x03804006};
// Addresses from here on belong to the controls a LinkedTree adds around its own.
constexpr std::uint32_t kPadding = 0x100000;

// The same layer with everything else both pages need around it, so that the
// screen links as the real one does and the host may write its texts.
struct LinkedTree : GuestTree {
  explicit LinkedTree(const std::vector<std::uint32_t>& ids) : GuestTree(ids) {
    constexpr std::uint32_t kOwner = 0x1000, kBands = 0x2800, kBandList = 0x3800;
    words[kOwner + 52] = kBands;
    words[kOwner + 56] = kLayer;
    words[kLayer + 176] = kOwner;
    words[kBands + 8] = 0x03800000;
    words[kBands + 36] = kBandList;
    words[kBandList] = kBandList;
    for (std::size_t i = 0; i < ids.size(); ++i) words[Control(i) + 68] = 0;
    std::uint32_t added = 0;
    const auto append = [&](std::uint32_t head, std::uint32_t& last, std::uint32_t id) {
      const auto node = kPadding + 0x100 * added, control = 2 * kPadding + 0x100 * added;
      ++added;
      words[last] = node;
      words[node] = head;
      words[node + 8] = control;
      words[control + 8] = id;
      words[control + 68] = 0;
      last = node;
    };
    auto row = ids.empty() ? kList : Node(ids.size() - 1);
    for (const auto id : kRowObjects) {
      if (std::find(ids.begin(), ids.end(), id) == ids.end()) append(kList, row, id);
    }
    auto band = kBandList;
    for (const auto id : kBandObjects) append(kBandList, band, id);
  }
};

void TestRowSearch() {
  using n3::recomp::FindXenosOptionValue;
  const auto finds = [](const GuestTree& tree, std::uint32_t resolution, std::uint32_t aa,
                        std::uint32_t layer = kLayer) {
    return FindXenosOptionValue(layer, VideoRow::Resolution, tree.Reader()) == resolution &&
           FindXenosOptionValue(layer, VideoRow::AntiAliasing, tree.Reader()) == aa;
  };
  const GuestTree complete(
      {kContrastButton, kResolutionButton, kResolutionText, kAaButton, kAaText});
  Check(finds(complete, Control(2), Control(4)), "find both value texts");
  Check(finds(complete, 0, 0, 0), "reject no layer");
  Check(finds({{kResolutionButton, kResolutionText}}, Control(1), 0),
        "a resource with only the first row keeps it");
  Check(finds({{kResolutionButton, kResolutionText, kAaButton}}, Control(1), 0),
        "a button without its value is not a row");
  Check(finds({{kResolutionText, kAaButton, kAaText}}, 0, Control(2)),
        "a value without its button is not a row");
  Check(finds({{kResolutionButton, kResolutionText, kAaButton, kAaText, kAaText}}, Control(1), 0),
        "reject two value texts with one ID");
  Check(finds({{kResolutionButton, kResolutionButton, kResolutionText, kAaButton, kAaText}}, 0,
              Control(4)),
        "reject two buttons with one ID");

  auto cycle = complete;
  cycle.words[Node(4)] = Node(0);
  Check(finds(cycle, 0, 0), "reject a list that never returns to its head");
  auto broken = complete;
  broken.words[Node(0) + 8] = 0;
  Check(finds(broken, 0, 0), "reject a node without a control");
  auto foreign = complete;
  foreign.words[kLayer + 8] = 0x03800000;
  Check(finds(foreign, 0, 0), "reject another screen");

  // An address the guest cannot read is not a control with ID zero.
  auto unreadable = complete;
  unreadable.words.erase(Control(0) + 8);
  Check(finds(unreadable, 0, 0), "reject a control whose ID cannot be read");
  auto zero = complete;
  zero.words[Control(0) + 8] = 0;
  Check(finds(zero, Control(2), Control(4)), "a readable zero ID is another control");
  auto wrapped = complete;
  wrapped.words[Node(0) + 8] = 0xFFFFFFF8;
  wrapped.words[0] = kContrastButton;
  Check(finds(wrapped, 0, 0), "reject a pointer whose field is past the address space");
}

// The hooks' guest calls for a layer that has no page lists around it. Every
// sound of a row is the one that moves.
XenosMenuGuest RowGuest(n3::recomp::GuestWordReader read, n3::recomp::ShowXenosLabel show,
                        std::function<void()> edit_sound = [] {}) {
  return {std::move(read),
          [](std::uint32_t, std::uint32_t) { Check(false, "a row test writes no attribute"); },
          [](std::uint32_t) { return true; },
          std::move(show),
          [edit_sound = std::move(edit_sound)](XenosSound sound) {
            Check(sound == XenosSound::Move, "a row only plays the sound of a change");
            edit_sound();
          },
          [](std::uint32_t) { Check(false, "a row test moves no focus"); },
          [](std::string_view) {}};
}

// The row tests look only at their own controls' texts.
n3::recomp::ShowXenosLabel Own(n3::recomp::ShowXenosLabel show) {
  return [show = std::move(show)](std::uint32_t text, const std::string& label) {
    return text >= kPadding || show(text, label);
  };
}

void OpenRows(XenosVideoOptions& options, std::uint32_t layer,
              const n3::recomp::GuestWordReader& read, const n3::recomp::ShowXenosLabel& show) {
  XenosOptionsPage page;
  n3::recomp::OpenXenosVideoRows(options, page, layer, RowGuest(read, Own(show)));
}

XenosVideoOptionsAction Dispatch(XenosVideoOptions& options, std::uint32_t layer,
                                 std::uint32_t control, std::uint32_t subtype,
                                 const n3::recomp::GuestWordReader& read,
                                 const n3::recomp::ShowXenosLabel& show,
                                 std::function<void()> edit_sound = [] {}) {
  XenosOptionsPage page;
  return n3::recomp::DispatchXenosVideoEvent(options, page, layer, control, subtype,
                                             RowGuest(read, Own(show), std::move(edit_sound)));
}

// What the hooks do with an open screen: which events reach the model and which
// value texts are written again.
void TestRowRouting(const fs::path& profile) {
  using Painted = std::vector<std::pair<std::uint32_t, std::string>>;
  constexpr auto kPass = XenosVideoOptionsAction::Pass;
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  const auto record = profile / "resolution.stable";
  Put(record, "N3S2 1920 1080 ssaa\n");
  const GuestTree complete = LinkedTree(
      {kContrastButton, kResolutionButton, kResolutionText, kAaButton, kAaText});
  const GuestTree partial({kContrastButton, kResolutionButton, kResolutionText});
  const auto resolution = Control(2), aa = Control(4);

  XenosVideoOptions options;
  options.Load(profile);
  Painted painted;
  const auto paint = [&](std::uint32_t text, const std::string& label) {
    painted.emplace_back(text, label);
    return true;
  };
  const auto sends = [&](const GuestTree& tree, std::uint32_t control, std::uint32_t subtype,
                         XenosVideoOptionsAction action, const Painted& expected) {
    painted.clear();
    return Dispatch(options, kLayer, control, subtype, tree.Reader(), paint,
                                   [] {}) == action &&
           painted == expected;
  };

  OpenRows(options, kLayer, complete.Reader(), paint);
  Check(painted == Painted{{resolution, "1080p"}, {aa, "SSAA"}}, "opening writes both rows");
  Check(sends(complete, kAaButton, kLeft, kConsume, {{aa, "FXAA"}}), "only AA changed");
  Check(sends(complete, 0, kBack, kPass, {{aa, "SSAA"}}), "discarding writes the row again");
  Check(sends(complete, kResolutionButton, kRight, kConsume, {{resolution, "1440p"}}),
        "only resolution changed");
  Check(sends(complete, kResolutionButton, kRight, kConsume, {{resolution, "4K"}, {aa, "Off"}}),
        "a 4K candidate writes both rows");
  Check(sends(complete, 0, kBack, kPass, {{resolution, "1080p"}, {aa, "SSAA"}}),
        "discarding a 4K candidate writes both rows");
  Check(sends(complete, kResolutionButton, kFocus, kPass, {}) &&
            sends(complete, kContrastButton, kRight, kPass, {}) &&
            sends(complete, kContrastButton, kAccept, kPass, {}),
        "other events go to the game");

  auto cycle = complete;
  cycle.words[Node(4)] = Node(0);
  auto foreign = complete;
  foreign.words[kLayer + 8] = 0x03800000;
  auto unreadable = complete;
  unreadable.words.erase(Control(0) + 8);
  for (const auto* tree : {&cycle, &foreign, &unreadable}) {
    Check(sends(*tree, kResolutionButton, kRight, kPass, {}) &&
              sends(*tree, kAaButton, kAccept, kPass, {}) && Shows(options, "1080p", "SSAA"),
          "a damaged list or another screen consumes nothing");
    painted.clear();
    OpenRows(options, kLayer, tree->Reader(), paint);
    Check(painted.empty(), "and gets no text");
  }

  const GuestTree old_partial = partial;
  const auto only = Control(2);
  painted.clear();
  OpenRows(options, kLayer, old_partial.Reader(), paint);
  Check(painted.empty(), "an incomplete screen gets no text");
  Check(sends(old_partial, kAaButton, kRight, kPass, {}) &&
            sends(old_partial, kAaButton, kAccept, kPass, {}),
        "events of a missing row go to the game");
  Check(sends(old_partial, kResolutionButton, kRight, kConsume, {}) &&
            sends(old_partial, kResolutionButton, kAccept, kConsume, {}) &&
            Shows(options, "1080p", "SSAA") && Get(record) == "N3S2 1920 1080 ssaa\n",
        "and what it cannot show it neither edits nor saves");
}

// What every saved pair boots with, and the ends of both selectors.
void TestVideoTable(const fs::path& profile) {
  const auto record = profile / "resolution.stable";
  const struct {
    const char* saved;
    Resolution output;
    AntiAliasing aa;
    int scale;
    const char* resolution;
    const char* label;
  } table[]{
      {"1280 720 off", {1280, 720}, AntiAliasing::Off, 1, "720p", "Off"},
      {"1280 720 fxaa", {1280, 720}, AntiAliasing::Fxaa, 1, "720p", "FXAA"},
      {"1280 720 ssaa", {1280, 720}, AntiAliasing::Ssaa, 2, "720p", "SSAA"},
      {"1920 1080 off", {1920, 1080}, AntiAliasing::Off, 2, "1080p", "Off"},
      {"1920 1080 fxaa", {1920, 1080}, AntiAliasing::Fxaa, 2, "1080p", "FXAA"},
      {"1920 1080 ssaa", {1920, 1080}, AntiAliasing::Ssaa, 3, "1080p", "SSAA"},
      {"2560 1440 off", {2560, 1440}, AntiAliasing::Off, 2, "1440p", "Off"},
      {"2560 1440 fxaa", {2560, 1440}, AntiAliasing::Fxaa, 2, "1440p", "FXAA"},
      {"2560 1440 ssaa", {2560, 1440}, AntiAliasing::Ssaa, 3, "1440p", "SSAA"},
      {"3840 2160 off", {3840, 2160}, AntiAliasing::Off, 3, "4K", "Off"},
      {"3840 2160 fxaa", {3840, 2160}, AntiAliasing::Fxaa, 3, "4K", "FXAA"},
      {"3840 2160 ssaa", {3840, 2160}, AntiAliasing::Off, 3, "4K", "Off"}};
  for (const auto& entry : table) {
    Put(record, std::string("N3S2 ") + entry.saved + "\n");
    XenosVideoOptions options;
    Check(options.Load(profile) == entry.scale && options.ActiveOutput() == entry.output &&
              options.ActiveAA() == entry.aa && Shows(options, entry.resolution, entry.label),
          entry.saved);
  }

  fs::remove(record);
  {
    XenosVideoOptions options;
    Check(options.Load(profile) == 2 && options.ActiveOutput() == Resolution{1920, 1080} &&
              options.ActiveAA() == AntiAliasing::Off && Shows(options, "1080p", "Off"),
          "new profile boots at 1080p without AA");
    Check(options.Handle(kResolutionButton, kAccept) == XenosVideoOptionsAction::Consume &&
              options.Handle(kAaButton, kAccept) == XenosVideoOptionsAction::Consume &&
              !fs::exists(record),
          "accept without a change writes nothing");
    Check(options.Handle(kAaButton, kLeft) == XenosVideoOptionsAction::Consume &&
              Shows(options, "1080p", "Off"),
          "AA left boundary");
    options.Handle(kAaButton, kRight);
    Check(Shows(options, "1080p", "FXAA"), "FXAA follows Off");
    options.Handle(kAaButton, kRight);
    Check(Shows(options, "1080p", "SSAA"), "SSAA follows FXAA");
    options.Handle(kAaButton, kRight);
    Check(Shows(options, "1080p", "SSAA"), "AA right boundary");
    options.Handle(kAaButton, kLeft);
    Check(Shows(options, "1080p", "FXAA"), "FXAA is left of SSAA");
    for (int i = 0; i < 4; ++i) options.Handle(kResolutionButton, kLeft);
    Check(Shows(options, "720p", "Off"), "resolution left boundary");
    for (int i = 0; i < 5; ++i) options.Handle(kResolutionButton, kRight);
    Check(Shows(options, "4K", "Off"), "resolution right boundary");
    Check(!fs::exists(record), "arrows alone write nothing");
  }
  Put(record, "N3S2 3840 2160 off\n");
  {
    XenosVideoOptions options;
    options.Load(profile);
    options.Handle(kAaButton, kRight);
    options.Handle(kAaButton, kRight);
    Check(Shows(options, "4K", "FXAA"), "4K stops at FXAA");
  }
  Put(record, "N3S1 1920 1080\n");
  {
    XenosVideoOptions options;
    options.Load(profile);
    options.Handle(kResolutionButton, kAccept);
    options.Handle(kAaButton, kRight);
    options.Handle(kAaButton, kLeft);
    options.Handle(kAaButton, kAccept);
    Check(Get(record) == "N3S1 1920 1080\n", "an old profile migrates only with a saved change");
  }
}

// Drafts, 4K, restart marks and one edited row at a time.
void TestVideoDrafts(const fs::path& profile) {
  const auto record = profile / "resolution.stable";
  Put(record, "N3S2 1920 1080 ssaa\n");
  {
    XenosVideoOptions options;
    Check(options.Load(profile) == 3, "1080p with SSAA renders at 3x");
    options.Handle(kResolutionButton, kRight);
    options.Handle(kResolutionButton, kRight);
    Check(Shows(options, "4K", "Off"), "a 4K candidate shows AA off");
    options.Handle(kResolutionButton, kLeft);
    Check(Shows(options, "1440p", "SSAA"), "leaving the 4K candidate brings SSAA back");
    options.Handle(kResolutionButton, kRight);
    for (const std::uint32_t subtype : {1u, 6u, 7u}) {
      Check(options.Handle(0, subtype) == XenosVideoOptionsAction::Pass &&
                Shows(options, "1080p", "SSAA"),
            "leaving restores the saved pair and passes through");
      options.Handle(kResolutionButton, kRight);
      options.Handle(kResolutionButton, kRight);
      Check(Shows(options, "4K", "Off"), "draft again");
    }
    for (const std::uint32_t subtype : {kAccept, kLeft, kRight}) {
      Check(options.Handle(0x03901007, subtype) == XenosVideoOptionsAction::Pass &&
                Shows(options, "4K", "Off"),
            "original rows keep their handler");
    }
    Check(Get(record) == "N3S2 1920 1080 ssaa\n", "nothing is saved without accept");
    Check(options.Handle(kResolutionButton, kAccept) == XenosVideoOptionsAction::Consume &&
              Shows(options, "4K *", "Off *") &&
              Get(record) == "N3S5 3840 2160 off fullscreen en on 4\n",
          "accepting 4K saves AA off and marks both rows");
    Check(options.ActiveOutput() == Resolution{1920, 1080} &&
              options.ActiveAA() == AntiAliasing::Ssaa,
          "the active pair waits for a restart");
    options.Open();
    Check(Shows(options, "4K *", "Off *"), "reopening shows the saved pair");
  }
  {
    XenosVideoOptions options;
    Check(options.Load(profile) == 3 && Shows(options, "4K", "Off"), "restart clears both marks");
    options.Handle(kResolutionButton, kLeft);
    options.Handle(kResolutionButton, kLeft);
    Check(Shows(options, "1080p", "Off"), "returning from saved 4K keeps AA off");
    options.Handle(kResolutionButton, kAccept);
    Check(Shows(options, "1080p *", "Off") &&
              Get(record) == "N3S5 1920 1080 off fullscreen en on 4\n",
          "only the changed row is marked");
  }
  {
    XenosVideoOptions options;
    options.Load(profile);
    options.Handle(kResolutionButton, kRight);
    options.Handle(kAaButton, kRight);
    Check(Shows(options, "1080p", "FXAA"), "editing AA starts from the saved pair");
    Check(options.Handle(kResolutionButton, kAccept) == XenosVideoOptionsAction::Consume &&
              Get(record) == "N3S5 1920 1080 off fullscreen en on 4\n" && Shows(options, "1080p", "FXAA"),
          "accept on the row that is not being edited writes nothing");
    options.Handle(kResolutionButton, kRight);
    Check(Shows(options, "1440p", "Off"), "editing resolution starts from the saved pair");
    options.Handle(kAaButton, kRight);
    options.Handle(kAaButton, kRight);
    options.Handle(kAaButton, kAccept);
    Check(Shows(options, "1080p", "SSAA *") &&
              Get(record) == "N3S5 1920 1080 ssaa fullscreen en on 4\n" &&
              options.ActiveAA() == AntiAliasing::Off,
          "accepted AA is pending restart");
    options.Handle(kResolutionButton, kRight);
    options.Handle(kResolutionButton, kAccept);
    Check(Shows(options, "1440p *", "SSAA *") &&
              Get(record) == "N3S5 2560 1440 ssaa fullscreen en on 4\n",
          "both pending rows are marked");
    XenosVideoOptions other;
    Check(other.Load(profile) == 0, "concurrent profile writer is excluded");
  }
  {
    XenosVideoOptions options;
    Check(options.Load(profile) == 3 && options.ActiveAA() == AntiAliasing::Ssaa &&
              options.ActiveOutput() == Resolution{2560, 1440},
          "the accepted pair is active on next boot");
  }
}

void TestVideoSaveFailures(const fs::path& profile) {
  const auto record = profile / "resolution.stable";
  Put(record, "N3S2 1920 1080 fxaa\n");
  {
    XenosVideoOptions options;
    options.Load(profile);
    BlockReplace blocked(record);
    options.Handle(kResolutionButton, kRight);
    Check(options.Handle(kResolutionButton, kAccept) == XenosVideoOptionsAction::SaveFailed &&
              Shows(options, "1080p !", "FXAA"),
          "a failed resolution save keeps the old pair");
    options.Handle(kAaButton, kRight);
    Check(Shows(options, "1080p", "SSAA"), "a new edit clears the failure mark");
    Check(options.Handle(kAaButton, kAccept) == XenosVideoOptionsAction::SaveFailed &&
              Shows(options, "1080p", "FXAA !"),
          "a failed AA save marks its own row");
    Check(Get(record) == "N3S2 1920 1080 fxaa\n", "the record is intact");
#ifndef _WIN32
    Check(blocked.refused() == 2, "both saves reached the replacement");
#endif
    options.Open();
    Check(Shows(options, "1080p", "FXAA"), "reopening clears the failure mark");
  }
  Put(record, "N3S2 1920 1080 ssaa\n");
  {
    // As when the directory cannot be synced after the record was replaced.
    XenosVideoOptions options([](n3::settings::FileRestartJournal& journal, Resolution output,
                                 AntiAliasing aa, DisplayMode mode, Language language, bool vsync,
                                 Anisotropic anisotropic,
                                 n3::settings::DrawDistance distance,
                                 n3::settings::MinimapSize minimap) {
      journal.SaveStableVideo(output, aa, mode, language, vsync, anisotropic, distance, minimap);
      return false;
    });
    options.Load(profile);
    options.Handle(kResolutionButton, kRight);
    options.Handle(kResolutionButton, kRight);
    Check(options.Handle(kResolutionButton, kAccept) == XenosVideoOptionsAction::SaveFailed &&
              Shows(options, "4K !", "Off *"),
          "a late failure reads back the pair that was written");
    Check(options.ActiveOutput() == Resolution{1920, 1080} &&
              options.ActiveAA() == AntiAliasing::Ssaa,
          "a late failure keeps the active pair");
    options.Open();
    Check(Shows(options, "4K *", "Off *"), "the written pair is pending restart");
    options.Handle(kAaButton, kRight);
    Check(options.Handle(kAaButton, kAccept) == XenosVideoOptionsAction::SaveFailed &&
              Shows(options, "4K *", "FXAA !"),
          "a late AA failure reads back both rows");
  }
}

// The guest allocation behind a text write can fail. Until a row shows what the
// model holds, no press may edit or save from it.
void TestRowRepaint(const fs::path& profile) {
  constexpr auto kPass = XenosVideoOptionsAction::Pass;
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  const auto record = profile / "resolution.stable";
  const GuestTree tree = LinkedTree({kResolutionButton, kResolutionText, kAaButton, kAaText});
  const auto resolution = Control(1), aa = Control(3);

  // The two value texts, holding the resource's placeholders until written.
  std::unordered_map<std::uint32_t, std::string> screen;
  std::set<std::uint32_t> failing;
  const auto paint = [&](std::uint32_t text, const std::string& label) {
    if (failing.contains(text)) return false;
    screen[text] = label;
    return true;
  };
  std::optional<XenosVideoOptions> options;
  const auto open = [&](const char* saved, std::set<std::uint32_t> fail) {
    options.reset();  // releases the profile lock
    Put(record, std::string("N3S2 1920 1080 ") + saved + "\n");
    options.emplace();
    options->Load(profile);
    screen = {{resolution, "1080p"}, {aa, "Off"}};
    failing = std::move(fail);
    OpenRows(*options, kLayer, tree.Reader(), paint);
  };
  const auto press = [&](std::uint32_t control, std::uint32_t subtype) {
    return Dispatch(*options, kLayer, control, subtype, tree.Reader(), paint,
                                   [] {});
  };
  const auto shows = [&](const char* first, const char* second) {
    return screen[resolution] == first && screen[aa] == second;
  };
  const auto stored = [&](const char* text) { return Get(record) == std::string(text) + "\n"; };
  // As accept writes it; opening a record rewrites nothing.
  const auto saved = [&](const char* pair) {
    return stored((std::string("N3S5 ") + pair + " fullscreen en on 4").c_str());
  };

  // Opening fails: AA shows the placeholder Off while the model holds FXAA.
  open("fxaa", {resolution, aa});
  Check(press(kAaButton, kRight) == kConsume && press(kAaButton, kAccept) == kConsume &&
            options->Label(VideoRow::AntiAliasing) == "FXAA" && stored("N3S2 1920 1080 fxaa"),
        "nothing is edited or saved while the rows cannot be written");
  failing.clear();
  Check(press(kAaButton, kRight) == kConsume && shows("1080p", "FXAA") &&
            options->Label(VideoRow::AntiAliasing) == "FXAA",
        "the first press after a failed write only shows the value");
  Check(press(kAaButton, kRight) == kConsume && shows("1080p", "SSAA") &&
            press(kAaButton, kAccept) == kConsume && saved("1920 1080 ssaa"),
        "the shown value can be edited and saved");

  // The write after an edit fails: the draft is not on screen, so it is not saved.
  open("fxaa", {});
  failing = {aa};
  press(kAaButton, kRight);
  Check(shows("1080p", "FXAA") && options->Label(VideoRow::AntiAliasing) == "SSAA",
        "the draft moved but its text did not");
  failing.clear();
  Check(press(kAaButton, kAccept) == kConsume && stored("N3S2 1920 1080 fxaa") &&
            shows("1080p", "SSAA"),
        "accept on a stale text shows it and saves nothing");
  Check(press(kAaButton, kAccept) == kConsume && saved("1920 1080 ssaa") &&
            shows("1080p", "SSAA *"),
        "accept again saves what is shown");

  // A 4K candidate turns AA off; that row failing also holds back the other one.
  open("ssaa", {});
  press(kResolutionButton, kRight);
  failing = {aa};
  press(kResolutionButton, kRight);
  Check(shows("4K", "SSAA"), "only the resolution text was written");
  Check(press(kResolutionButton, kAccept) == kConsume && stored("N3S2 1920 1080 ssaa"),
        "a pair that is half shown is not saved");
  failing.clear();
  Check(press(kResolutionButton, kAccept) == kConsume && shows("4K", "Off") &&
            stored("N3S2 1920 1080 ssaa") && press(kResolutionButton, kAccept) == kConsume &&
            saved("3840 2160 off"),
        "once both are shown the pair is saved");

  // A write that failed stays pending: the restart mark and a discarded draft
  // both appear on a later event, even one that belongs to the game.
  open("off", {});
  press(kAaButton, kRight);
  failing = {aa};
  press(kAaButton, kAccept);
  Check(saved("1920 1080 fxaa") && shows("1080p", "FXAA"), "saved without its mark");
  failing.clear();
  Check(press(kAaButton, kFocus) == kPass && shows("1080p", "FXAA *"),
        "the mark is written on the next event");
  press(kResolutionButton, kRight);
  failing = {resolution};
  Check(press(0, kBack) == kPass && options->Label() == "1080p" && shows("1440p", "FXAA *"),
        "discarding passes even when it cannot be shown");
  failing.clear();
  Check(press(kContrastButton, kFocus) == kPass && shows("1080p", "FXAA *"),
        "the discarded draft leaves the screen on the next event");
}
// The original rows sound only when a press changes their value.
void TestEditSound(const fs::path& profile) {
  const auto record = profile / "resolution.stable";
  const GuestTree tree = LinkedTree(
      {kContrastButton, kResolutionButton, kResolutionText, kAaButton, kAaText});

  bool writable = true;
  const auto paint = [&](std::uint32_t, const std::string&) { return writable; };
  std::optional<XenosVideoOptions> options;
  const auto open = [&](const char* saved, bool can_write, bool can_save = true) {
    options.reset();  // releases the profile lock
    Put(record, std::string("N3S2 1920 1080 ") + saved + "\n");
    if (can_save) {
      options.emplace();
    } else {
      options.emplace([](auto&, auto, auto, auto, auto, auto, auto, auto, auto) { return false; });
    }
    options->Load(profile);
    writable = can_write;
    OpenRows(*options, kLayer, tree.Reader(), paint);
  };
  // How many times one event plays the sound.
  const auto sounds = [&](std::uint32_t control, std::uint32_t subtype) {
    int played = 0;
    Dispatch(*options, kLayer, control, subtype, tree.Reader(), paint,
                            [&] { ++played; });
    return played;
  };

  open("off", true);
  Check(sounds(kAaButton, kRight) == 1 && sounds(kAaButton, kRight) == 1 &&
            sounds(kAaButton, kLeft) == 1,
        "every AA change sounds");
  Check(sounds(kAaButton, kLeft) == 1 && sounds(kAaButton, kLeft) == 0,
        "the first AA value does not sound again");
  Check(sounds(kResolutionButton, kRight) == 1 && sounds(kResolutionButton, kRight) == 1,
        "every resolution change sounds once, also when it turns AA off");
  Check(sounds(kResolutionButton, kRight) == 0 && sounds(kResolutionButton, kLeft) == 1,
        "the last resolution does not sound again");
  Check(sounds(kResolutionButton, kAccept) == 0 && sounds(kResolutionButton, kFocus) == 0 &&
            sounds(kContrastButton, kRight) == 0 && sounds(0, kBack) == 0,
        "only the arrows of a video row sound");
  sounds(kResolutionButton, kRight);
  Check(sounds(kAaButton, kLeft) == 0,
        "dropping the other row's draft does not sound for an unchanged row");

  open("ssaa", true);
  sounds(kResolutionButton, kRight);
  sounds(kResolutionButton, kRight);
  Check(sounds(kAaButton, kRight) == 1, "AA returning from a 4K candidate sounds");

  open("off", false);
  Check(sounds(kAaButton, kRight) == 0, "nothing sounds while the rows cannot be written");
  writable = true;
  Check(sounds(kAaButton, kRight) == 0 && sounds(kAaButton, kRight) == 1,
        "the press that only shows the value is silent");
  writable = false;
  Check(sounds(kAaButton, kRight) == 0, "a change that cannot be shown is silent");

  open("off", true, false);
  sounds(kAaButton, kRight);
  Check(sounds(kAaButton, kAccept) == 0 && options->Label(VideoRow::AntiAliasing) == "Off !",
        "a failed save does not sound");
  Check(sounds(kAaButton, kLeft) == 0, "clearing the failure mark is not a value change");
}

constexpr std::uint32_t kModeButton = 0x0390100A, kModeText = 0x0390400A;

bool SameRows(const GuestTree& tree, std::uint32_t resolution, std::uint32_t aa,
              std::uint32_t mode) {
  using n3::recomp::FindXenosOptionValue;
  return FindXenosOptionValue(kLayer, VideoRow::Resolution, tree.Reader()) == resolution &&
         FindXenosOptionValue(kLayer, VideoRow::AntiAliasing, tree.Reader()) == aa &&
         FindXenosOptionValue(kLayer, VideoRow::DisplayMode, tree.Reader()) == mode;
}

// The options screen with its three video rows, driven as the hooks drive it.
// Control(0) is an original row; the value texts are Control(2), (4) and (6).
struct ModeScreen {
  fs::path record;
  GuestTree tree = LinkedTree({kContrastButton, kResolutionButton, kResolutionText, kAaButton,
                               kAaText, kModeButton, kModeText});
  std::unordered_map<std::uint32_t, std::string> screen;
  std::set<std::uint32_t> failing;
  std::vector<DisplayMode> requests;
  bool accept_requests = true;
  int saves = 0, sounds = 0;
  std::optional<XenosVideoOptions> options;
  // The record cannot be read at the next boot, or after the next save.
  bool unreadable_boot = false, unreadable_after_save = false;
  // Saves replace the record and then report a failure.
  bool late = false;
  std::optional<DenyRead> denied;

  explicit ModeScreen(const fs::path& profile) : record(profile / "resolution.stable") {}

  auto Paint() {
    return [this](std::uint32_t text, const std::string& label) {
      if (failing.contains(text)) return false;
      screen[text] = label;
      return true;
    };
  }

  // Boots on the given record; `late_failure` replaces the record and then
  // reports a failure, as a directory that cannot be synced does.
  void Boot(const char* saved, std::optional<DisplayMode> forced = std::nullopt,
            bool late_failure = false, std::uint32_t language = 1) {
    options.reset();  // releases the profile lock
    denied.reset();
    Put(record, std::string(saved) + "\n");
    late = late_failure;
    options.emplace([this](n3::settings::FileRestartJournal& journal, Resolution output,
                           AntiAliasing aa, DisplayMode mode, Language language, bool vsync,
                           Anisotropic anisotropic,
                                 n3::settings::DrawDistance distance,
                                 n3::settings::MinimapSize minimap) {
      ++saves;
      const bool written =
          journal.SaveStableVideo(output, aa, mode, language, vsync, anisotropic, distance, minimap);
      if (unreadable_after_save) denied.emplace(record);
      return written && !late;
    });
    options->SetLanguage(language);
    options->SetDisplayModeRequest([this](DisplayMode mode) {
      requests.push_back(mode);
      return accept_requests;
    });
    if (unreadable_boot) denied.emplace(record);
    unreadable_boot = unreadable_after_save = false;
    options->Load(record.parent_path(), forced);
    screen.clear();
    failing.clear();
    requests.clear();
    accept_requests = true;
    saves = sounds = 0;
    Open();
  }
  void Open() {
    OpenRows(*options, kLayer, tree.Reader(), Paint());
  }
  XenosVideoOptionsAction Press(std::uint32_t control, std::uint32_t subtype) {
    return Dispatch(*options, kLayer, control, subtype, tree.Reader(),
                                               Paint(), [this] { ++sounds; });
  }
  std::string Mode() { return screen[Control(6)]; }
  std::string Row(std::size_t control) { return screen[Control(control)]; }
  bool Saved(const char* text) const { return Get(record) == std::string(text) + "\n"; }
};

using Requests = std::vector<DisplayMode>;
constexpr auto kFull = DisplayMode::Fullscreen;
constexpr auto kWindow = DisplayMode::Windowed;

void TestDisplayModeRow(const fs::path& profile) {
  constexpr auto kPass = XenosVideoOptionsAction::Pass;
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  ModeScreen ui(profile);

  ui.Boot("N3S2 1920 1080 off");
  Check(SameRows(ui.tree, Control(2), Control(4), Control(6)), "find the three value texts");
  Check(ui.Row(2) == "1080p" && ui.Row(4) == "Off" && ui.Mode() == "Fullscreen" &&
            ui.options->ActiveDisplayMode() == kFull,
        "an earlier record opens fullscreen in all three rows");
  Check(ui.Press(kModeButton, kRight) == kConsume && ui.Mode() == "Windowed" && ui.sounds == 1 &&
            ui.saves == 0 && ui.requests.empty(),
        "an arrow only prepares the mode");
  Check(ui.Press(kModeButton, kRight) == kConsume && ui.sounds == 1, "windowed is the last value");

  // Two opposite presses leave nothing to accept.
  Check(ui.Press(kModeButton, kLeft) == kConsume && ui.Mode() == "Fullscreen" && ui.sounds == 2,
        "the opposite press returns");
  Check(ui.Press(kModeButton, kLeft) == kConsume && ui.sounds == 2, "fullscreen is the first value");
  Check(ui.Press(kModeButton, kAccept) == kConsume && ui.saves == 0 && ui.requests.empty() &&
            ui.Saved("N3S2 1920 1080 off"),
        "accept without a change neither writes nor requests");

  ui.Press(kModeButton, kRight);
  Check(ui.Press(kModeButton, kAccept) == kConsume && ui.Saved("N3S5 1920 1080 off windowed en on 4") &&
            ui.requests == Requests{kWindow} && ui.Mode() == "Windowed" && ui.sounds == 3,
        "accept saves, requests and shows no restart mark");
  Check(ui.options->Label() == "1080p" && ui.options->Label(VideoRow::AntiAliasing) == "Off",
        "the other rows gain no mark");
  Check(ui.Press(kModeButton, kAccept) == kConsume && ui.saves == 1 &&
            ui.requests == Requests{kWindow},
        "accept again does nothing");
  // Opposite choices accepted one after the other reach the window in order.
  ui.Press(kModeButton, kLeft);
  ui.Press(kModeButton, kAccept);
  ui.Press(kModeButton, kRight);
  ui.Press(kModeButton, kAccept);
  Check(ui.requests == Requests{kWindow, kFull, kWindow} && ui.saves == 3 &&
            ui.Saved("N3S5 1920 1080 off windowed en on 4"),
        "every accepted change is requested in order");

  // Back, and losing the screen's focus, drop the draft.
  for (const std::uint32_t subtype : {1u, 6u, 7u}) {
    ui.Press(kModeButton, kLeft);
    Check(ui.Mode() == "Fullscreen", "drafted");
    Check(ui.Press(0, subtype) == kPass && ui.Mode() == "Windowed" && ui.saves == 3,
          "leaving discards the mode draft");
  }
  ui.Press(kModeButton, kLeft);
  ui.Open();
  Check(ui.Mode() == "Windowed", "reopening shows the saved mode");
  Check(ui.Press(kModeButton, kFocus) == kPass && ui.Press(kContrastButton, kRight) == kPass,
        "other events of the row and other rows go to the game");

  // One row is edited at a time, and the other rows keep the saved mode.
  ui.Press(kModeButton, kLeft);
  ui.Press(kResolutionButton, kRight);
  Check(ui.Mode() == "Windowed" && ui.Row(2) == "1440p", "editing another row drops the mode draft");
  Check(ui.Press(kModeButton, kAccept) == kConsume && ui.saves == 3,
        "accept on the row that is not being edited writes nothing");
  ui.Press(kResolutionButton, kAccept);
  Check(ui.Saved("N3S5 2560 1440 off windowed en on 4") && ui.requests.size() == 3 &&
            ui.Row(2) == "1440p *",
        "saving resolution keeps the mode and requests nothing");
  Check(ui.options->ActiveDisplayMode() == kFull, "the boot mode does not change");
}

// --fullscreen on the command line holds the mode for the whole run.
void TestForcedDisplayMode(const fs::path& profile) {
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  ModeScreen ui(profile);
  const struct { const char* saved; DisplayMode forced; const char* shown; } table[]{
      {"fullscreen", kWindow, "Windowed"},
      {"windowed", kFull, "Fullscreen"},
      {"windowed", kWindow, "Windowed"},
      {"fullscreen", kFull, "Fullscreen"}};
  for (const auto& entry : table) {
    const auto before = std::string("N3S3 1920 1080 off ") + entry.saved;
    ui.Boot(before.c_str(), entry.forced);
    Check(ui.Mode() == entry.shown && ui.options->ActiveDisplayMode() == entry.forced,
          "the row shows the mode in effect");
    for (const std::uint32_t subtype : {kLeft, kRight, kAccept, kLeft, kAccept, kRight}) {
      Check(ui.Press(kModeButton, subtype) == kConsume && ui.Mode() == entry.shown,
            "a forced row consumes the press");
    }
    Check(ui.sounds == 0 && ui.saves == 0 && ui.requests.empty() && ui.Saved(before.c_str()),
          "a forced row neither sounds nor writes");
    ui.Press(kAaButton, kRight);
    ui.Press(kModeButton, kRight);
    Check(ui.Row(4) == "FXAA", "a press on the forced row leaves another draft alone");
    ui.Press(kAaButton, kAccept);
    Check(ui.Saved((std::string("N3S5 1920 1080 fxaa ") + entry.saved + " en on 4").c_str()) &&
              ui.requests.empty() && ui.Mode() == entry.shown,
          "another row saves and keeps the preference");
  }
}

void TestDisplayModeFailures(const fs::path& profile) {
  using Action = XenosVideoOptionsAction;
  ModeScreen ui(profile);

  // The record cannot be replaced: nothing changes and the window stays.
  ui.Boot("N3S3 1920 1080 off fullscreen");
  {
    BlockReplace blocked(ui.record);
    ui.Press(kModeButton, kRight);
    Check(ui.Press(kModeButton, kAccept) == Action::SaveFailed && ui.Mode() == "Fullscreen !" &&
              ui.requests.empty() && ui.Saved("N3S3 1920 1080 off fullscreen"),
          "an early failure keeps the saved mode and the window");
    ui.Press(kResolutionButton, kRight);
    Check(ui.Press(kResolutionButton, kAccept) == Action::SaveFailed && ui.Row(2) == "1080p !" &&
              ui.requests.empty(),
          "another row's failure leaves the window alone");
#ifndef _WIN32
    Check(blocked.refused() == 2, "both saves reached the replacement");
#endif
  }

  // The record was replaced before the failure: the window follows it.
  ui.Boot("N3S3 1920 1080 off fullscreen", std::nullopt, true);
  ui.Press(kModeButton, kRight);
  Check(ui.Press(kModeButton, kAccept) == Action::SaveFailed && ui.Mode() == "Windowed !" &&
            ui.requests == Requests{kWindow} && ui.Saved("N3S5 1920 1080 off windowed en on 4"),
        "a late failure reconciles the window with the record");
  ui.Open();
  Check(ui.Mode() == "Windowed", "reopening clears the failure mark");
  ui.Press(kResolutionButton, kRight);
  Check(ui.Press(kResolutionButton, kAccept) == Action::SaveFailed && ui.Row(2) == "1440p !" &&
            ui.requests.size() == 1,
        "a window already in that mode is not asked again");

  // The window did not take the request: the row says so and accept retries.
  ui.Boot("N3S3 1920 1080 off fullscreen");
  ui.accept_requests = false;
  ui.Press(kModeButton, kRight);
  Check(ui.Press(kModeButton, kAccept) == Action::ApplyFailed && ui.Mode() == "Windowed !" &&
            ui.Saved("N3S5 1920 1080 off windowed en on 4") && ui.requests == Requests{kWindow},
        "a refused request is reported on its row");
  Check(ui.Press(kModeButton, kAccept) == Action::ApplyFailed && ui.requests.size() == 2 &&
            ui.saves == 1,
        "accept asks again without writing again");
  ui.accept_requests = true;
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.Mode() == "Windowed" &&
            ui.requests.size() == 3 && ui.saves == 1,
        "a retry that is taken clears the mark");
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.requests.size() == 3,
        "and nothing is left to ask");

  // Retrying after leaving the screen, and giving up by returning to fullscreen.
  ui.Boot("N3S3 1920 1080 off fullscreen");
  ui.accept_requests = false;
  ui.Press(kModeButton, kRight);
  ui.Press(kModeButton, kAccept);
  ui.Open();
  ui.accept_requests = true;
  ui.Press(kModeButton, kLeft);
  ui.Press(kModeButton, kRight);
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.requests.size() == 2 &&
            ui.saves == 1 && ui.Mode() == "Windowed",
        "choosing the saved mode again asks the window for it");
  ui.Boot("N3S3 1920 1080 off fullscreen");
  ui.accept_requests = false;
  ui.Press(kModeButton, kRight);
  ui.Press(kModeButton, kAccept);
  ui.Press(kModeButton, kLeft);
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.requests.size() == 1 &&
            ui.Saved("N3S5 1920 1080 off fullscreen en on 4") && ui.Mode() == "Fullscreen",
        "returning to the mode of the window needs no request");

  // The mark stays while the window lacks the saved mode, and only accept on
  // the mode row asks again.
  ui.Boot("N3S3 1920 1080 off fullscreen");
  ui.accept_requests = false;
  ui.Press(kModeButton, kRight);
  ui.Press(kModeButton, kAccept);
  ui.Open();
  Check(ui.Mode() == "Windowed !", "reopening still shows the mode is not applied");
  Check(ui.Press(kModeButton, kAccept) == Action::ApplyFailed && ui.requests.size() == 2 &&
            ui.saves == 1 && ui.Mode() == "Windowed !",
        "accept alone asks again after reopening");
  ui.accept_requests = true;
  ui.Press(kAaButton, kRight);
  Check(ui.Press(kAaButton, kAccept) == Action::Consume &&
            ui.Saved("N3S5 1920 1080 fxaa windowed en on 4") && ui.requests.size() == 2 &&
            ui.Mode() == "Windowed !",
        "accepting another row does not ask for the pending mode");
  ui.Press(kModeButton, kLeft);
  Check(ui.Mode() == "Fullscreen", "the mode the window has carries no mark");
  ui.Press(0, kBack);
  Check(ui.Mode() == "Windowed !", "back to the pending mode");
  ui.Press(kAaButton, kRight);
  const auto sounds = ui.sounds;
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.requests.size() == 3 &&
            ui.requests.back() == kWindow && ui.Mode() == "Windowed" && ui.saves == 2 &&
            ui.sounds == sounds && ui.Row(4) == "SSAA",
        "accept on the mode row applies it and leaves another draft alone");

  // A failed save of another row while the mode is pending asks nothing either.
  ui.Boot("N3S3 1920 1080 off fullscreen");
  ui.accept_requests = false;
  ui.Press(kModeButton, kRight);
  ui.Press(kModeButton, kAccept);
  {
    BlockReplace blocked(ui.record);
    ui.Press(kAaButton, kRight);
    Check(ui.Press(kAaButton, kAccept) == Action::SaveFailed && ui.requests.size() == 1 &&
              ui.Mode() == "Windowed !" && ui.Row(4) == "Off !",
          "an early failure leaves the pending mode for its own row");
  }

  // A late failure whose request is refused stays pending too.
  ui.Boot("N3S3 1920 1080 off fullscreen", std::nullopt, true);
  ui.accept_requests = false;
  ui.Press(kModeButton, kRight);
  Check(ui.Press(kModeButton, kAccept) == Action::SaveFailed && ui.Mode() == "Windowed !" &&
            ui.requests == Requests{kWindow},
        "a late failure asks for the mode that was written");
  ui.Open();
  ui.accept_requests = true;
  Check(ui.Mode() == "Windowed !" && ui.Press(kModeButton, kAccept) == Action::Consume &&
            ui.requests.size() == 2 && ui.Mode() == "Windowed",
        "and can be applied later");

  // A record read only after boot may name a mode the window does not have.
  if (DenyRead::Works()) {
    ui.unreadable_boot = true;
    ui.Boot("N3S3 1920 1080 off windowed");
    ui.denied.reset();
    ui.Press(kAaButton, kRight);
    ui.Press(kAaButton, kAccept);
    Check(ui.Mode() == "Windowed !" && ui.requests.empty(), "recovered but not applied");
    Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.requests == Requests{kWindow} &&
              ui.Mode() == "Windowed" && ui.saves == 0,
          "accept applies the recovered mode");
  }

  // Without a way to ask the window, the preference is saved and marked.
  XenosVideoOptions bare;
  ui.options.reset();
  Put(ui.record, "N3S3 1920 1080 off fullscreen\n");
  bare.Load(profile);
  bare.Handle(kModeButton, kRight);
  Check(bare.Handle(kModeButton, kAccept) == Action::ApplyFailed &&
            bare.Label(VideoRow::DisplayMode) == "Windowed !" &&
            ui.Saved("N3S5 1920 1080 off windowed en on 4"),
        "no dispatcher counts as a refused request");
}

// A record that cannot be read holds choices the menu never saw, so no accept
// may write over them until it has read them.
void TestUnreadableProfile(const fs::path& profile) {
  if (!DenyRead::Works()) return;
  using Action = XenosVideoOptionsAction;
  ModeScreen ui(profile);
  constexpr auto kPrevious = "N3S3 1920 1080 off windowed";

  // With the mode held by the command line, and without it.
  for (const auto forced : {std::optional<DisplayMode>(kFull), std::optional<DisplayMode>()}) {
    // Still unreadable when accepting.
    ui.unreadable_boot = true;
    ui.Boot(kPrevious, forced);
    ui.Press(kAaButton, kRight);
    Check(ui.Press(kAaButton, kAccept) == Action::SaveFailed && ui.saves == 0 &&
              ui.Row(4) == "Off !",
          "nothing is written over a record that was never read");
    ui.denied.reset();
    Check(ui.Saved(kPrevious), "the unread record is intact");

    // Readable again: the first accept only shows what the record holds.
    ui.unreadable_boot = true;
    ui.Boot("N3S3 2560 1440 fxaa windowed", forced);
    ui.denied.reset();
    ui.Press(kAaButton, kRight);
    Check(ui.Press(kAaButton, kAccept) == Action::SaveFailed && ui.saves == 0 &&
              ui.Saved("N3S3 2560 1440 fxaa windowed") && ui.Row(2) == "1440p *" &&
              ui.Row(4) == "FXAA !" && ui.requests.empty(),
          "recovering the record writes nothing and shows its choices");
    ui.Press(kAaButton, kRight);
    Check(ui.Press(kAaButton, kAccept) == Action::Consume && ui.saves == 1 &&
              ui.Saved("N3S5 2560 1440 ssaa windowed en on 4"),
          "an edit of the recovered choices keeps the others");
  }

  // The same when the reread after a failed save cannot read it.
  ui.Boot("N3S3 1920 1080 off fullscreen", std::nullopt, true);
  ui.unreadable_after_save = true;
  ui.Press(kAaButton, kRight);
  Check(ui.Press(kAaButton, kAccept) == Action::SaveFailed && ui.saves == 1, "late failure");
  ui.Press(kResolutionButton, kRight);
  Check(ui.Press(kResolutionButton, kAccept) == Action::SaveFailed && ui.saves == 1,
        "a record left unreadable is not written over");
  ui.denied.reset();
  Check(ui.Saved("N3S5 1920 1080 fxaa fullscreen en on 4"), "the late write is still there");
}

// While the record cannot be read, what the menu remembers may be stale: accept
// only reads it again, whatever the row and whether or not anything changed.
void TestAcceptRereadsFirst(const fs::path& profile) {
  if (!DenyRead::Works()) return;
  using Action = XenosVideoOptionsAction;
  ModeScreen ui(profile);

  // A refused request, then a write that lands but fails and cannot be reread.
  ui.Boot("N3S3 1920 1080 off fullscreen");
  ui.accept_requests = false;
  ui.Press(kModeButton, kRight);
  Check(ui.Press(kModeButton, kAccept) == Action::ApplyFailed, "windowed is left pending");
  ui.accept_requests = true;
  ui.late = ui.unreadable_after_save = true;
  ui.Press(kModeButton, kLeft);
  Check(ui.Press(kModeButton, kAccept) == Action::SaveFailed && ui.saves == 2 &&
            ui.requests.size() == 1,
        "the late write of fullscreen cannot be read back");
  ui.late = ui.unreadable_after_save = false;

  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.requests.size() == 1 &&
            ui.saves == 2,
        "a stale pending mode is not requested while the record is unreadable");
  ui.denied.reset();
  ui.Press(kAaButton, kRight);
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.requests.size() == 1 &&
            ui.saves == 2 && ui.Mode() == "Fullscreen" && ui.Row(4) == "Off" &&
            ui.Saved("N3S5 1920 1080 off fullscreen en on 4"),
        "the first accept that can read only shows what was written");
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.requests.size() == 1,
        "nothing is pending after it");

  // The failed row keeps its mark while no accept can confirm what was written,
  // also when nothing else says the window and the record differ.
  ui.Boot("N3S3 1920 1080 off fullscreen");
  ui.late = ui.unreadable_after_save = true;
  ui.Press(kModeButton, kRight);
  Check(ui.Press(kModeButton, kAccept) == Action::SaveFailed && ui.Mode() == "Fullscreen !",
        "the late write of windowed cannot be read back");
  ui.late = ui.unreadable_after_save = false;
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.Mode() == "Fullscreen !" &&
            ui.saves == 1 && ui.requests.empty(),
        "accept on a still unreadable record keeps the warning");
  ui.denied.reset();

  // A profile unread at boot: accept with no arrow, or on a value equal to the
  // provisional one, recovers it too.
  ui.unreadable_boot = true;
  ui.Boot("N3S3 2560 1440 fxaa windowed");
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.saves == 0 &&
            ui.Mode() == "Fullscreen",
        "still unreadable");
  ui.denied.reset();
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.saves == 0 &&
            ui.requests.empty() && ui.Row(2) == "1440p *" && ui.Row(4) == "FXAA *" &&
            ui.Mode() == "Windowed !",
        "accept alone recovers the record and requests nothing");
  Check(ui.Press(kModeButton, kAccept) == Action::Consume && ui.requests == Requests{kWindow} &&
            ui.Mode() == "Windowed" && ui.saves == 0,
        "the next one applies the mode");
  for (const std::uint32_t button : {kResolutionButton, kAaButton}) {
    ui.unreadable_boot = true;
    ui.Boot("N3S3 2560 1440 fxaa windowed");
    ui.denied.reset();
    ui.Press(button, kRight);
    ui.Press(button, kLeft);
    Check(ui.Press(button, kAccept) == Action::Consume && ui.saves == 0 && ui.requests.empty() &&
              ui.Row(2) == "1440p *" && ui.Row(4) == "FXAA *" && ui.Mode() == "Windowed !",
          "accepting the provisional value recovers the record");
  }
}

// A value the player cannot read stops the presses that could change it:
// resolution and AA move together at 4K, the display mode stands alone.
void TestDisplayModeText(const fs::path& profile) {
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  constexpr auto kPass = XenosVideoOptionsAction::Pass;
  ModeScreen ui(profile);
  ui.Boot("N3S3 1920 1080 off fullscreen");
  ui.failing = {Control(6)};
  ui.Press(kModeButton, kRight);
  Check(ui.Mode() == "Fullscreen" && ui.sounds == 0, "the draft moved but its text did not");
  ui.failing.clear();
  Check(ui.Press(kModeButton, kAccept) == kConsume && ui.Mode() == "Windowed" && ui.saves == 0 &&
            ui.requests.empty(),
        "accept on a stale mode only shows it");
  // With only the mode text failing, the other rows keep working.
  for (const auto forced : {std::optional<DisplayMode>(), std::optional<DisplayMode>(kWindow)}) {
    ui.Boot("N3S3 1920 1080 off fullscreen", forced);
    ui.failing = {Control(6)};
    ui.Open();  // the mode text cannot be written
    Check(ui.Press(kAaButton, kRight) == kConsume && ui.Row(4) == "FXAA" && ui.sounds == 1,
          "a stale mode text does not hold back AA");
    Check(ui.Press(kResolutionButton, kRight) == kConsume && ui.Row(2) == "1440p",
          "nor resolution");
    Check(ui.Press(kResolutionButton, kAccept) == kConsume && ui.saves == 1 &&
              ui.Saved("N3S5 2560 1440 off fullscreen en on 4"),
          "and they can be accepted");
    Check(ui.Press(kModeButton, kRight) == kConsume && ui.Press(kModeButton, kAccept) == kConsume &&
              ui.saves == 1 && ui.requests.empty(),
          "the unread mode is neither edited nor saved");
    ui.failing.clear();
    ui.Press(kAaButton, kRight);
    Check(ui.Mode() == (forced ? "Windowed" : "Fullscreen"), "its text is retried by other rows");
  }

  // The other way round: an unreadable resolution or AA does not hold the mode.
  for (const std::size_t text : {2u, 4u}) {
    ui.Boot("N3S3 1920 1080 off fullscreen");
    ui.failing = {Control(text)};
    ui.Open();
    Check(ui.Press(kModeButton, kRight) == kConsume && ui.Mode() == "Windowed" &&
              ui.Press(kModeButton, kAccept) == kConsume &&
              ui.Saved("N3S5 1920 1080 off windowed en on 4") && ui.requests == Requests{kWindow},
          "the mode row only needs its own text");
    Check(ui.Press(kAaButton, kRight) == kConsume &&
              ui.options->Label(VideoRow::AntiAliasing) == "Off" &&
              ui.Press(kResolutionButton, kRight) == kConsume &&
              ui.options->Label() == "1080p",
          "resolution and AA still hold each other back");
  }

  // A page built before the third row, and one whose mode value is ambiguous.
  const GuestTree two({kContrastButton, kResolutionButton, kResolutionText, kAaButton, kAaText});
  const GuestTree twice({kContrastButton, kResolutionButton, kResolutionText, kAaButton, kAaText,
                         kModeButton, kModeText, kModeText});
  const GuestTree lonely(
      {kContrastButton, kResolutionButton, kResolutionText, kAaButton, kAaText, kModeButton});
  for (const auto* tree : {&two, &twice, &lonely}) {
    ui.Boot("N3S3 1920 1080 off fullscreen");
    ui.tree = *tree;
    ui.screen.clear();
    ui.Open();
    Check(SameRows(ui.tree, Control(2), Control(4), 0) && ui.Row(2).empty() &&
              ui.Row(4).empty() && ui.Mode().empty() && ui.Row(7).empty(),
          "an incomplete screen gets no text");
    Check(ui.Press(kModeButton, kRight) == kPass && ui.Press(kModeButton, kAccept) == kPass &&
              ui.options->Label(VideoRow::DisplayMode) == "Fullscreen",
          "a button without one value goes to the game");
    Check(ui.Press(kResolutionButton, kRight) == kConsume && ui.Row(2).empty() &&
              ui.options->Label() == "1080p",
          "and the other rows are not edited unseen");
    ui.tree = ModeScreen(profile).tree;
  }
}

// The dynamic text uses the game's language and its font's CP1252 bytes.
void TestDisplayModeLanguages(const fs::path& profile) {
  const struct { std::uint32_t language; const char* full; const char* window; } table[]{
      {1, "Fullscreen", "Windowed"},
      {4, "Plein \xE9" "cran", "Fen\xEAtr\xE9"},
      {3, "Vollbild", "Fenster"},
      {6, "Schermo intero", "Finestra"},
      {5, "Pantalla completa", "Ventana"},
      // A language the game cannot run in reads as English.
      {2, "Fullscreen", "Windowed"}};
  ModeScreen ui(profile);
  for (const auto& entry : table) {
    ui.Boot("N3S3 1920 1080 off fullscreen", std::nullopt, false, entry.language);
    Check(ui.Mode() == entry.full, "open in the game's language");
    ui.Press(kModeButton, kRight);
    Check(ui.Mode() == entry.window && ui.sounds == 1, "edit in the game's language");
    ui.Press(0, kBack);
    Check(ui.Mode() == entry.full, "discard in the game's language");
    ui.Boot("N3S3 1920 1080 off windowed", std::nullopt, false, entry.language);
    Check(ui.Mode() == entry.window && ui.Row(2) == "1080p" && ui.Row(4) == "Off",
          "the other rows read the same in every language");
    {
      BlockReplace blocked(ui.record);
      ui.Press(kModeButton, kLeft);
      ui.Press(kModeButton, kAccept);
    }
    Check(ui.Mode() == std::string(entry.window) + " !", "the failure mark follows the name");
  }
}

// A guest call made by a hook. A synchronous reentry starts from the thread
// context's r1, so the call has to move that one and give the registers back.
void TestGuestCall() {
  struct Register {
    std::uint64_t u64 = 0;
  };
  struct Fpscr {
    std::uint32_t csr = 0;
    std::uint32_t restored = 0;
    void RestoreGuestBits(std::uint32_t saved) { restored = saved; }
  };
  struct Context {
    Register r1, r3;
    Fpscr fpscr;
  };
  Context context{{0x1000}, {7}, {5, 0}};
  const Context* ran_on = nullptr;
  std::uint64_t stack = 0;
  n3::recomp::CallGuestInPlace(context, [&](Context& call) {
    ran_on = &call;
    stack = call.r1.u64;
    call.r1.u64 -= 128;
    call.r3.u64 = 9;
    call.fpscr.csr = 1;
  });
  Check(ran_on == &context, "the guest runs on the thread context itself");
  Check(stack == 0x1000 - 176, "below the pad the SDK leaves");
  Check(context.r1.u64 == 0x1000 && context.r3.u64 == 7, "the hook gets its registers back");
  Check(context.fpscr.restored == 5, "the float mode goes back through the host");
}

// The post effect the host writes before the guest GPU exists. A command line
// value of --swap_post_effect wins whatever it is, so the host writes nothing:
// --swap_post_effect=none over a saved FXAA, or fxaa over SSAA.
void TestSwapEffect(const fs::path& profile) {
  using n3::recomp::XenosSwapEffect;
  const auto record = profile / "resolution.stable";
  const struct {
    const char* saved;
    int scale;
    std::string_view effect;
  } table[]{{"off", 2, "none"}, {"fxaa", 2, "fxaa_extreme"}, {"ssaa", 3, "none"}};
  for (const auto& entry : table) {
    Put(record, std::string("N3S2 1920 1080 ") + entry.saved + "\n");
    XenosVideoOptions options;
    // The draw scale follows the profile with or without the command line.
    Check(options.Load(profile) == entry.scale &&
              XenosSwapEffect(options.ActiveAA(), false) == entry.effect &&
              !XenosSwapEffect(options.ActiveAA(), true),
          entry.saved);
  }
}

// The game root holds the prepared data: a folder, a link to one, and on Linux
// a default.xex that is itself a link to the imported original.
void TestGameRoot(const fs::path& work) {
  using n3::recomp::CheckXenosGameRoot;
  // SHA-256 of "abc".
  constexpr auto hash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
  const auto root = work / u8"N3 de prueba \u65e5\u672c" / "game";
  fs::create_directories(root);
  const auto xex = root / "default.xex";
  const auto utf8 = xex.u8string();
  const std::string name(utf8.begin(), utf8.end());

  std::string error;
  const auto refused = [&](const fs::path& game, const char* reason) {
    error.clear();
    return !CheckXenosGameRoot(game, hash, error) && error.find(reason) != std::string::npos;
  };
  Check(refused(root, "is missing") && error.find(name) != std::string::npos,
        "reject a root without its XEX and name the file");
  Check(refused(work / "no-game", "is missing"), "reject a missing root");
  fs::create_directory(xex);
  Check(refused(root, "not a regular file") || refused(root, "cannot be opened"),
        "reject a directory as XEX");
  fs::remove(xex);
  std::ofstream(xex, std::ios::binary) << "abd";
  Check(refused(root, "SHA-256") && error.find(name) != std::string::npos,
        "reject a different XEX");
  std::ofstream(xex, std::ios::binary) << "abc";
  Check(CheckXenosGameRoot(root, hash, error), "accept the supported XEX");
  Check(CheckXenosGameRoot(root / ".", hash, error), "however the root is spelled");
#ifndef _WIN32
  // The bootstrap links unchanged files to the imported original.
  fs::rename(xex, work / "original.xex");
  fs::create_symlink(work / "original.xex", xex);
  Check(CheckXenosGameRoot(root, hash, error), "accept a linked XEX");
  fs::create_directory_symlink(root, work / "linked-game");
  Check(CheckXenosGameRoot(work / "linked-game", hash, error), "accept a linked root");
  std::ofstream(work / "original.xex", std::ios::binary) << "abd";
  Check(refused(root, "SHA-256"), "reject a link to a different XEX");
#endif
}

// The `fullscreen` option as the SDK's registry behaves: after a write it no
// longer says that the value came from the command line.
struct FakeFullscreen {
  bool value = true;
  bool command_line = false;
  std::vector<bool> writes;
  n3::recomp::FullscreenOption Option() {
    return {[this] { return command_line; }, [this] { return value; },
            [this](bool on) {
              writes.push_back(on);
              value = on;
              command_line = false;
              return true;
            }};
  }
};

// What the host does with the option before the SDK creates the window.
void TestBootFullscreen(const fs::path& profile) {
  using n3::recomp::LoadXenosVideoOptions;
  const auto record = profile / "resolution.stable";
  const struct {
    const char* name;
    const char* saved;  // nothing: a new profile
    bool command_line, value;
    std::vector<bool> writes;
    DisplayMode mode;
  } table[]{
      {"the saved window reaches the option", "N3S3 1920 1080 off windowed", false, true, {false},
       DisplayMode::Windowed},
      {"the saved mode replaces a value from elsewhere", "N3S3 1920 1080 off fullscreen", false,
       false, {true}, DisplayMode::Fullscreen},
      {"a new profile is fullscreen", nullptr, false, true, {true}, DisplayMode::Fullscreen},
      {"--fullscreen=false holds the run", "N3S3 1920 1080 off fullscreen", true, false, {},
       DisplayMode::Windowed},
      {"--fullscreen holds it although it is the default", "N3S3 1920 1080 off windowed", true,
       true, {}, DisplayMode::Fullscreen}};
  for (const auto& entry : table) {
    fs::remove(record);
    if (entry.saved) Put(record, std::string(entry.saved) + "\n");
    FakeFullscreen option;
    option.command_line = entry.command_line;
    option.value = entry.value;
    XenosVideoOptions options;
    const auto scale = LoadXenosVideoOptions(options, profile, option.Option());
    Check(scale == 2 && option.writes == entry.writes && options.ActiveDisplayMode() == entry.mode &&
              option.value == (entry.mode == DisplayMode::Fullscreen) &&
              options.Value(VideoRow::DisplayMode) ==
                  (entry.mode == DisplayMode::Fullscreen ? "Fullscreen" : "Windowed"),
          entry.name);
    // With the command line the row cannot move; without it the row edits.
    options.Handle(0x0390100A, entry.mode == DisplayMode::Fullscreen ? kRight : kLeft);
    Check((options.Value(VideoRow::DisplayMode) ==
           (entry.mode == DisplayMode::Fullscreen ? "Fullscreen" : "Windowed")) ==
              entry.command_line,
          std::string("row: ") + entry.name);
  }

  XenosVideoOptions first;
  first.Load(profile);
  FakeFullscreen option;
  XenosVideoOptions second;
  Check(LoadXenosVideoOptions(second, profile, option.Option()) == 0 && option.writes.empty(),
        "a profile in use leaves the option alone");
}

// A UI thread's queue and the window it changes.
struct FakeUi {
  std::deque<std::function<void()>> queue;
  bool accepting = true;
  bool window_exists = true;
  std::vector<DisplayMode> window;  // every change the window received
  n3::recomp::UiDisplayModeQueue::Post Post() {
    return [this](std::function<void()> function) {
      if (!accepting) return false;
      queue.push_back(std::move(function));
      return true;
    };
  }
  n3::recomp::UiDisplayModeQueue::Apply Apply() {
    return [this](DisplayMode mode) {
      Check(window_exists, "a destroyed window is not touched");
      window.push_back(mode);
    };
  }
  void Run() {
    while (!queue.empty()) {
      auto function = std::move(queue.front());
      queue.pop_front();
      function();
    }
  }
};

// Accepted modes cross from the guest thread to the UI thread.
void TestUiDisplayModeQueue(const fs::path& profile) {
  using Action = XenosVideoOptionsAction;
  FakeUi ui;
  ModeScreen screen(profile);
  std::optional<n3::recomp::UiDisplayModeQueue> queue;
  const auto boot = [&] {
    ui = {};
    queue.emplace(ui.Post(), ui.Apply());
    screen.Boot("N3S3 1920 1080 off fullscreen");
    screen.options->SetDisplayModeRequest(
        [&](DisplayMode mode) { return queue->Request(mode); });
  };
  const auto accept = [&](std::uint32_t arrow) {
    screen.Press(kModeButton, arrow);
    return screen.Press(kModeButton, kAccept);
  };

  boot();
  Check(accept(kRight) == Action::Consume && accept(kLeft) == Action::Consume &&
            accept(kRight) == Action::Consume,
        "three changes are taken");
  Check(ui.queue.size() == 3 && ui.window.empty(), "the guest queues them and does not wait");
  ui.Run();
  Check(ui.window == Requests{kWindow, kFull, kWindow}, "the window gets them in order");
  Check(screen.Press(kModeButton, kAccept) == Action::Consume && ui.queue.empty(),
        "accept without a change queues nothing");

  boot();
  ui.accepting = false;
  Check(accept(kRight) == Action::ApplyFailed && screen.Mode() == "Windowed !" && ui.queue.empty(),
        "a closed queue is reported");
  ui.accepting = true;
  Check(screen.Press(kModeButton, kAccept) == Action::Consume && ui.queue.size() == 1 &&
            screen.Mode() == "Windowed",
        "and the request can be tried again");
  ui.Run();
  Check(ui.window == Requests{kWindow}, "the retry reaches the window");

  // The window goes away with a request still queued.
  boot();
  accept(kRight);
  queue->Close();
  ui.window_exists = false;
  ui.Run();
  Check(ui.window.empty(), "a queued request does nothing after the close");
  Check(!queue->Request(kFull) && ui.queue.empty(), "nothing is queued after the close");

  // The queued work does not reach back into the object that queued it.
  boot();
  accept(kRight);
  queue.reset();
  ui.Run();
  Check(ui.window == Requests{kWindow}, "queued work stands on its own");
}

constexpr std::uint32_t kLanguageButton = 0x0390100B, kVideoButton = 0x0390100C;
constexpr std::uint32_t kVSyncButton = 0x0390100D, kFilterButton = 0x0390100E;
constexpr std::uint32_t kLanguageText = 0x0390400B, kVSyncText = 0x0390400C;
constexpr std::uint32_t kFilterText = 0x0390400D;
constexpr std::uint32_t kUp = 6, kDown = 7;

// Those of the Video page, hidden by the resource.
const std::set<std::uint32_t> kVideoObjects{
    0x03905009, 0x03901008, 0x03904008, 0x0390500A, 0x03901009, 0x03904009,
    0x0390500B, 0x0390100A, 0x0390400A, 0x0390500E, 0x0390100D, 0x0390400C,
    0x0390500F, 0x0390100E, 0x0390400D, 0x03905010, 0x0390100F, 0x0390400E, 0x0380500B,
    0x0380500C, 0x03804006};
const std::vector<std::uint32_t> kFirstFocus{0x03901001, 0x03901002, 0x03901003, 0x03901004,
                                             0x03901005, 0x03901006, 0x03901007, 0x0390100B,
                                             0x0390100C};
const std::vector<std::uint32_t> kVideoFocus{0x03901008, 0x03901009, 0x0390100A, 0x0390100D,
                                             0x0390100E, 0x0390100F};
// A bit that neither page owns.
constexpr std::uint32_t kOtherBit = 0x400;

bool IsButton(std::uint32_t id) { return (id & 0xFFFFF000) == 0x03901000; }
bool IsSlider(std::uint32_t id) { return (id & 0xFFFFF000) == 0x03906000; }

// The attribute each control is loaded with.
std::uint32_t LoadedAttribute(std::uint32_t id) {
  if (kVideoObjects.contains(id)) return kOtherBit | 0x12;
  return kOtherBit | (IsButton(id) || IsSlider(id) ? 0x03 : 0x13);
}

// The whole options screen: the owner, its two layers and their children.
struct FullScreen {
  static constexpr std::uint32_t kOwner = 0x1000, kBands = 0x2800, kBandList = 0x3800;
  std::unordered_map<std::uint32_t, std::uint32_t> words;
  std::unordered_map<std::uint32_t, std::uint32_t> objects;  // ID to address

  void List(std::uint32_t head, const std::vector<std::uint32_t>& ids, std::uint32_t base) {
    auto previous = head;
    for (std::size_t i = 0; i < ids.size(); ++i) {
      const auto node = base + 0x80000 + 16 * static_cast<std::uint32_t>(i);
      const auto control = base + 0x100 * static_cast<std::uint32_t>(i);
      words[previous] = node;
      words[node] = head;
      words[node + 8] = control;
      words[control + 8] = ids[i];
      words[control + 68] = LoadedAttribute(ids[i]);
      words[control + 88] = 0;
      objects[ids[i]] = control;
      previous = node;
    }
    if (ids.empty()) words[head] = head;
  }

  // `base` places the controls: another opening has other addresses.
  void Build(std::uint32_t base = 0x100000, const std::vector<std::uint32_t>& rows = kRowObjects,
             const std::vector<std::uint32_t>& bands = kBandObjects) {
    words.clear();
    objects.clear();
    words[kOwner + 48] = 0x2400;
    words[kOwner + 52] = kBands;
    words[kOwner + 56] = kLayer;
    words[kLayer + 8] = 0x03900000;
    words[kLayer + 36] = kList;
    words[kLayer + 176] = kOwner;
    words[kBands + 8] = 0x03800000;
    words[kBands + 36] = kBandList;
    List(kList, rows, base);
    List(kBandList, bands, base + 0x100000);
    // A slider is paired with its button, which keeps the focus off it.
    for (std::uint32_t i = 1; i <= 7; ++i) {
      if (objects.contains(0x03906000 + i) && objects.contains(0x03901000 + i))
        words[objects[0x03906000 + i] + 88] = objects[0x03901000 + i];
    }
  }

  std::uint32_t Attribute(std::uint32_t id) const { return words.at(objects.at(id) + 68); }

  // The rows the game's up and down walk: the layer's children in order, without
  // those with bit 0x10 or a partner.
  std::vector<std::uint32_t> Focusable() const {
    std::vector<std::uint32_t> ids;
    for (auto node = words.at(kList); node != kList; node = words.at(node)) {
      const auto control = words.at(node + 8);
      if (!(words.at(control + 68) & 0x10) && !words.at(control + 88))
        ids.push_back(words.at(control + 8));
    }
    return ids;
  }

  // Every control looks as the given page should: its own shown, the other
  // hidden, and the rest of the attribute untouched.
  bool Shows(bool video) const {
    for (const auto* layer : {&kRowObjects, &kBandObjects}) {
      for (const auto id : *layer) {
        const bool visible = kVideoObjects.contains(id) == video;
        const auto shown = IsButton(id) || IsSlider(id) ? 0x03u : 0x13u;
        if (Attribute(id) != (kOtherBit | (visible ? shown : 0x12u))) return false;
      }
    }
    return true;
  }
};

// FullScreen has the reader GuestTree has.
n3::recomp::GuestWordReader ReaderOf(const std::unordered_map<std::uint32_t, std::uint32_t>& words) {
  return [&words](std::uint32_t address) -> std::optional<std::uint32_t> {
    const auto found = words.find(address);
    if (found == words.end()) return std::nullopt;
    return found->second;
  };
}

// The options screen with both pages, driven as the hooks drive it.
struct Menu {
  fs::path record;
  FullScreen screen;
  XenosOptionsPage page;
  std::optional<XenosVideoOptions> options;
  std::unordered_map<std::uint32_t, std::string> texts;  // by control address
  std::set<std::uint32_t> failing;                       // text IDs that cannot be written
  std::set<std::uint32_t> read_only;                     // guest words that cannot be written
  std::vector<std::uint32_t> writes;                     // addresses written
  std::vector<std::uint32_t> focused;                    // IDs focused
  std::vector<std::uint32_t> focus_rows;                 // what up and down walked then
  std::vector<XenosSound> sounds;
  std::vector<std::string> warnings;
  std::vector<bool> vsync;
  std::vector<Anisotropic> filters;
  std::vector<DisplayMode> modes;
  // What the boot itself applied.
  std::vector<bool> boot_vsync;
  std::vector<Anisotropic> boot_filters;
  bool take_vsync = true, take_filter = true, late = false;
  int saves = 0;

  explicit Menu(const fs::path& profile) : record(profile / "resolution.stable") {}

  // Boots on the record in the game's language; `hold` is the command line.
  void Boot(const std::string& saved, std::uint32_t language = 1,
            const std::function<void(XenosVideoOptions&)>& hold = {}) {
    options.reset();  // releases the profile lock
    Put(record, saved + "\n");
    late = false;
    options.emplace([this](n3::settings::FileRestartJournal& journal, Resolution output,
                           AntiAliasing aa, DisplayMode mode, Language chosen, bool sync,
                           Anisotropic anisotropic,
                                 n3::settings::DrawDistance distance,
                                 n3::settings::MinimapSize minimap) {
      ++saves;
      return journal.SaveStableVideo(output, aa, mode, chosen, sync, anisotropic, distance, minimap) && !late;
    });
    options->SetLanguage(language);
    options->SetDisplayModeRequest([this](DisplayMode mode) {
      modes.push_back(mode);
      return true;
    });
    options->SetVSyncRequest([this](bool on) {
      vsync.push_back(on);
      return take_vsync;
    });
    options->SetAnisotropicRequest([this](Anisotropic level) {
      filters.push_back(level);
      return take_filter;
    });
    if (hold) hold(*options);
    options->Load(record.parent_path());
    take_vsync = take_filter = true;
    options->ApplySaved(VideoRow::VSync);
    options->ApplySaved(VideoRow::Anisotropic);
    screen.Build();
    texts.clear();
    failing.clear();
    read_only.clear();
    Open();
    boot_vsync = vsync;
    boot_filters = filters;
    vsync.clear();
    filters.clear();
    modes.clear();
    saves = 0;
  }

  XenosMenuGuest Guest() {
    return {ReaderOf(screen.words),
            [this](std::uint32_t address, std::uint32_t value) {
              Check(screen.words.contains(address), "write inside a control");
              Check(!read_only.contains(address), "write to a protected word");
              writes.push_back(address);
              screen.words[address] = value;
            },
            [this](std::uint32_t address) { return !read_only.contains(address); },
            [this](std::uint32_t text, const std::string& label) {
              if (failing.contains(screen.words.at(text + 8))) return false;
              texts[text] = label;
              return true;
            },
            [this](XenosSound sound) { sounds.push_back(sound); },
            [this](std::uint32_t control) {
              focused.push_back(screen.words.at(control + 8));
              focus_rows = screen.Focusable();
            },
            [this](std::string_view warning) { warnings.emplace_back(warning); }};
  }

  void Forget() {
    writes.clear();
    focused.clear();
    focus_rows.clear();
    sounds.clear();
    warnings.clear();
  }

  void Open() {
    Forget();
    n3::recomp::OpenXenosVideoRows(*options, page, kLayer, Guest());
  }

  XenosVideoOptionsAction Press(std::uint32_t control, std::uint32_t subtype) {
    return n3::recomp::DispatchXenosVideoEvent(*options, page, kLayer, control, subtype, Guest());
  }

  std::string Text(std::uint32_t id) const {
    const auto found = texts.find(screen.objects.at(id));
    return found == texts.end() ? std::string() : found->second;
  }
  bool Saved(const std::string& text) const { return Get(record) == text + "\n"; }
  bool Silent() const { return sounds.empty(); }
  // One arrow that changed its row: its new text and the sound.
  bool Moves(std::uint32_t button, std::uint32_t arrow, std::uint32_t text, const char* shown) {
    const auto before = sounds.size();
    return Press(button, arrow) == XenosVideoOptionsAction::Consume && Text(text) == shown &&
           sounds.size() == before + 1 && sounds.back() == XenosSound::Move;
  }
  // One arrow at the end of its row: nothing changes and nothing sounds.
  bool Stays(std::uint32_t button, std::uint32_t arrow, std::uint32_t text, const char* shown) {
    const auto before = sounds.size();
    return Press(button, arrow) == XenosVideoOptionsAction::Consume && Text(text) == shown &&
           sounds.size() == before;
  }
};

void TestPageNavigation(const fs::path& profile) {
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  constexpr auto kPass = XenosVideoOptionsAction::Pass;
  Menu menu(profile);
  menu.Boot("N3S2 1920 1080 off");
  Check(menu.page.bound && !menu.page.video && menu.writes.empty() && menu.focused.empty() &&
            menu.Silent() && menu.warnings.empty(),
        "an opening binds both pages and moves nothing");
  Check(menu.screen.Shows(false) && menu.screen.Focusable() == kFirstFocus,
        "the first page walks the original rows, Language and Video");
  Check(menu.Text(kLanguageText) == "English" && menu.Text(kResolutionText) == "1080p" &&
            menu.Text(kVSyncText) == "On" && menu.Text(kFilterText) == "4x",
        "every value is written at opening, on both pages");

  Check(menu.Press(kVideoButton, kRight) == kConsume &&
            menu.Press(kVideoButton, kLeft) == kConsume && menu.writes.empty() &&
            menu.focused.empty() && menu.Silent() && !menu.page.video,
        "the arrows do nothing on the Video entry");

  Check(menu.Press(kVideoButton, kAccept) == kConsume && menu.page.video &&
            menu.screen.Shows(true),
        "accept on Video swaps the pages");
  Check(menu.focused == std::vector<std::uint32_t>{kResolutionButton} &&
            menu.focus_rows == kVideoFocus && menu.sounds == std::vector{XenosSound::Move},
        "then focuses Resolution, with both pages already updated, and sounds");
  std::set<std::uint32_t> attributes;
  for (const auto& [id, address] : menu.screen.objects) attributes.insert(address + 68);
  for (const auto address : menu.writes)
    Check(attributes.contains(address), "only attributes are written");
  Check(menu.screen.words[menu.screen.objects[0x03906004] + 88] ==
            menu.screen.objects[0x03901004],
        "sliders keep their partner");

  // B on every row, with and without a draft.
  const struct {
    std::uint32_t button, text, arrow;
    const char* saved;
  } rows[]{{kResolutionButton, kResolutionText, kRight, "1080p"},
           {kAaButton, kAaText, kRight, "Off"},
           {kModeButton, kModeText, kRight, "Fullscreen"},
           {kVSyncButton, kVSyncText, kLeft, "On"},
           {kFilterButton, kFilterText, kRight, "4x"}};
  for (const auto& row : rows) {
    for (const bool draft : {false, true}) {
      if (!menu.page.video) menu.Press(kVideoButton, kAccept);
      if (draft) {
        menu.Press(row.button, row.arrow);
        Check(menu.Text(row.text) != row.saved, "drafted");
      }
      menu.Forget();
      Check(menu.Press(row.button, kBack) == kConsume && !menu.page.video &&
                menu.screen.Shows(false),
            "B returns to the first page and is not the game's");
      Check(menu.focused == std::vector<std::uint32_t>{kVideoButton} &&
                menu.focus_rows == kFirstFocus && menu.sounds == std::vector{XenosSound::Back},
            "with the focus on Video and the sound of going back");
      Check(menu.Text(row.text) == row.saved && menu.saves == 0 && menu.vsync.empty() &&
                menu.filters.empty() && menu.modes.empty() && menu.Saved("N3S2 1920 1080 off"),
            "and the draft dropped");
    }
  }

  menu.Forget();
  Check(menu.Press(kVideoButton, kBack) == kPass && menu.Press(kLanguageButton, kBack) == kPass &&
            menu.Press(kContrastButton, kBack) == kPass && menu.writes.empty() &&
            menu.focused.empty() && menu.Silent(),
        "B on the first page is the game's");
  Check(menu.Press(kVideoButton, kUp) == kPass && menu.Press(kLanguageButton, kDown) == kPass,
        "up and down are the game's");
  menu.Press(kVideoButton, kAccept);
  Check(menu.Press(kResolutionButton, kUp) == kPass &&
            menu.Press(kFilterButton, kDown) == kPass && menu.page.video,
        "on both pages");

  // A new screen may reuse the owner's address with other children.
  menu.screen.Build(0x400000);
  menu.Open();
  Check(menu.page.bound && !menu.page.video, "an opening starts on the first page");
  menu.Forget();
  Check(menu.Press(kVideoButton, kAccept) == kConsume && menu.screen.Shows(true) &&
            !menu.writes.empty(),
        "and binds its own controls");
  for (const auto address : menu.writes)
    Check(address >= 0x400000, "nothing of the earlier opening is kept");
}

// Without both complete lists the pages cannot be swapped, so nothing is written.
void TestPageDamage(const fs::path& profile) {
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  Menu menu(profile);
  menu.Boot("N3S2 1920 1080 off");
  const auto refused = [&](const char* what) {
    menu.texts.clear();
    menu.Open();
    Check(!menu.page.bound && menu.writes.empty() && menu.warnings.size() == 1, what);
    Check(menu.texts.empty(), std::string("no text either: ") + what);
    if (menu.screen.objects.contains(kVideoButton)) {
      Check(menu.Press(kVideoButton, kAccept) == kConsume && !menu.page.video &&
                menu.writes.empty() && menu.focused.empty() && menu.Silent() &&
                menu.warnings.size() == 1,
            std::string("Video does nothing: ") + what);
      Check(menu.texts.empty(), std::string("and writes no text: ") + what);
    }
  };
  for (const bool band : {false, true}) {
    const auto& ids = band ? kBandObjects : kRowObjects;
    for (std::size_t i = 0; i < ids.size(); ++i) {
      for (const bool twice : {false, true}) {
        auto changed = ids;
        if (twice) {
          changed.push_back(ids[i]);
        } else {
          changed.erase(changed.begin() + static_cast<std::ptrdiff_t>(i));
        }
        menu.screen.Build(0x100000, band ? kRowObjects : changed, band ? changed : kBandObjects);
        refused(twice ? "a duplicated ID" : "a missing ID");
      }
    }
    // A list cut short, and one that never returns to its head.
    const auto head = band ? FullScreen::kBandList : kList;
    for (const bool cycle : {false, true}) {
      menu.screen.Build();
      auto node = menu.screen.words[head];
      while (menu.screen.words[node] != head) node = menu.screen.words[node];
      menu.screen.words[node] = cycle ? menu.screen.words[head] : 0;
      refused(cycle ? "a list that never ends" : "a list cut short");
    }
  }
  menu.screen.Build();
  menu.screen.words.erase(menu.screen.objects[0x03804006] + 68);
  refused("an attribute that cannot be read");
  menu.screen.Build();
  menu.screen.words[FullScreen::kBands + 8] = 0x03900000;
  refused("another layer in the band's place");
  menu.screen.Build();
  menu.screen.words[FullScreen::kOwner + 56] = 0;
  refused("a layer its owner does not hold");

  // A control the pages do not name stays as it is.
  auto extra = kRowObjects;
  extra.push_back(0x03905020);
  menu.screen.Build(0x100000, extra);
  menu.Open();
  Check(menu.page.bound && menu.warnings.empty() &&
            menu.Press(kVideoButton, kAccept) == kConsume && menu.page.video,
        "an unknown child does not disable the page");

  // A value text that is out of date holds back its own row.
  menu.Boot("N3S3 1920 1080 off fullscreen");
  menu.failing = {kVSyncText};
  menu.Press(kVideoButton, kAccept);
  menu.Press(kVSyncButton, kLeft);
  Check(menu.Text(kVSyncText) == "On", "the draft moved but its text did not");
  menu.failing.clear();
  Check(menu.Press(kVSyncButton, kAccept) == kConsume && menu.Text(kVSyncText) == "Off" &&
            menu.saves == 0 && menu.vsync.empty(),
        "the first accept only shows it");
  menu.failing = {kResolutionText, kAaText};
  menu.Open();
  menu.Press(kVideoButton, kAccept);
  Check(menu.Press(kFilterButton, kRight) == kConsume && menu.Text(kFilterText) == "8x" &&
            menu.Press(kFilterButton, kAccept) == kConsume && menu.saves == 1,
        "another row's stale text does not hold the filter");
}

// The game blocks the vibration bar while vibration is off, and hides some
// controls of its own: the pages give every control back as it was.
void TestPageKeepsGameBits(const fs::path& profile) {
  Menu menu(profile);
  menu.Boot("N3S2 1920 1080 off");
  const auto bar = menu.screen.objects[0x03906006] + 68;
  menu.screen.words[menu.screen.objects[0x03905007] + 68] &= ~0x01u;
  const auto attributes = [&] {
    std::map<std::uint32_t, std::uint32_t> all;
    for (const auto& [id, address] : menu.screen.objects)
      all[id] = menu.screen.words.at(address + 68);
    return all;
  };
  // The player can change vibration between two visits to the Video page.
  for (const bool blocked : {true, false, true}) {
    auto& word = menu.screen.words[bar];
    word = blocked ? word | 0x10 : word & ~0x10u;
    const auto before = attributes();
    menu.Press(kVideoButton, kAccept);
    Check(menu.screen.Shows(true), "the first page is hidden whatever it held");
    menu.Press(kResolutionButton, kBack);
    Check(attributes() == before, blocked ? "a blocked bar stays blocked" : "and a free one free");
  }
}

// B on the Video page is never the game's, even when the first page cannot be
// restored: the game would save and leave the screen.
void TestPageBackWithoutRestore(const fs::path& profile) {
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  Menu menu(profile);
  menu.Boot("N3S3 1920 1080 off fullscreen");
  menu.Press(kVideoButton, kAccept);
  menu.Press(kVSyncButton, kLeft);
  // A band is no longer found under its ID.
  const auto band = menu.screen.objects[0x03804006] + 8;
  menu.screen.words[band] = 0x03804020;
  const auto texts = menu.texts;
  menu.Forget();
  Check(menu.Press(kVSyncButton, kBack) == kConsume && menu.page.video && menu.writes.empty() &&
            menu.focused.empty() && menu.Silent() && menu.texts == texts,
        "B stays in the screen and writes nothing");
  Check(menu.Press(kVSyncButton, kBack) == kConsume && menu.Press(kVSyncButton, kUp) ==
                XenosVideoOptionsAction::Pass && menu.texts == texts,
        "every time, and no text is written meanwhile");
  menu.screen.words[band] = 0x03804006;
  menu.Forget();
  Check(menu.Press(kVSyncButton, kBack) == kConsume && !menu.page.video &&
            menu.screen.Shows(false) && menu.sounds == std::vector{XenosSound::Back} &&
            menu.Text(kVSyncText) == "On",
        "and leaves the page once it can, with the draft dropped");
}

// A protected word among the targets stops the swap before its first write.
void TestPageProtection(const fs::path& profile) {
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  Menu menu(profile);
  menu.Boot("N3S2 1920 1080 off");
  // The last target of all: every other one would be written before it.
  const auto last = menu.screen.objects[0x03804006] + 68;

  menu.read_only = {last};
  menu.Forget();
  Check(menu.Press(kVideoButton, kAccept) == kConsume && !menu.page.video && menu.writes.empty() &&
            menu.focused.empty() && menu.Silent() && menu.screen.Shows(false),
        "protected after opening: Video writes nothing");

  menu.read_only.clear();
  menu.Press(kVideoButton, kAccept);
  menu.read_only = {last};
  menu.Forget();
  Check(menu.Press(kResolutionButton, kBack) == kConsume && menu.page.video &&
            menu.writes.empty() && menu.focused.empty() && menu.Silent() &&
            menu.screen.Shows(true),
        "protected on the Video page: B writes nothing");

  menu.screen.Build();
  menu.read_only = {last};
  menu.texts.clear();
  menu.Open();
  Check(!menu.page.bound && menu.warnings.size() == 1 && menu.texts.empty() &&
            menu.writes.empty(),
        "protected at opening: the pages are not linked");
}

// What a record holds after the full tuple is written.
std::string Record(const char* tail) { return std::string("N3S5 1920 1080 off fullscreen ") + tail; }

// The names are in the bytes of the font of the session that shows them: only
// the English one lacks ç and ñ. A language the game cannot run in reads as English.
void TestLanguageNames(const fs::path& profile) {
  const struct {
    std::uint32_t session;
    const char* french;
    const char* spanish;
  } table[]{{1, "Francais", "Espanol"},       {2, "Francais", "Espanol"},
            {3, "Fran\xE7" "ais", "Espa\xF1ol"}, {4, "Fran\xE7" "ais", "Espa\xF1ol"},
            {5, "Fran\xE7" "ais", "Espa\xF1ol"}, {6, "Fran\xE7" "ais", "Espa\xF1ol"}};
  Menu menu(profile);
  for (const auto& entry : table) {
    menu.Boot(Record("en on 4"), entry.session);
    // The row's own value while it is edited, and with the restart mark.
    menu.Press(kLanguageButton, kRight);
    Check(menu.Moves(kLanguageButton, kRight, kLanguageText, entry.french), "French in its row");
    Check(menu.Moves(kLanguageButton, kRight, kLanguageText, entry.spanish), "Spanish in its row");
    menu.Press(kLanguageButton, kAccept);
    // The session that runs in a language has nothing to restart for.
    Check(menu.Text(kLanguageText) == std::string(entry.spanish) + (entry.session == 5 ? "" : " *") &&
              menu.Saved(Record("es on 4")),
          "marked as it is shown, saved as it is");
    // The record holds the language, not its spelling.
    menu.Boot(Record("fr on 4"), entry.session);
    Check(menu.Text(kLanguageText) == std::string(entry.french) + (entry.session == 4 ? "" : " *"),
          "saved French");
  }
}

void TestLanguageRow(const fs::path& profile) {
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  constexpr auto kPass = XenosVideoOptionsAction::Pass;
  // The English session's font has no ç or ñ, so it shows these two without them.
  constexpr auto kFrench = "Francais", kSpanish = "Espanol";
  Menu menu(profile);
  menu.Boot("N3S3 1920 1080 off fullscreen");
  Check(menu.Text(kLanguageText) == "English" &&
            menu.options->ActiveLanguage() == Language::English,
        "an earlier record is English");
  Check(menu.Stays(kLanguageButton, kLeft, kLanguageText, "English"), "English is first");
  const char* order[]{"Deutsch", kFrench, kSpanish, "Italiano"};
  for (const auto* name : order)
    Check(menu.Moves(kLanguageButton, kRight, kLanguageText, name), name);
  Check(menu.Stays(kLanguageButton, kRight, kLanguageText, "Italiano"), "Italiano is last");
  Check(menu.Moves(kLanguageButton, kLeft, kLanguageText, kSpanish), "back to Spanish");
  Check(menu.saves == 0, "arrows save nothing");
  Check(menu.Press(kLanguageButton, kAccept) == kConsume && menu.saves == 1 &&
            menu.Saved(Record("es on 4")) &&
            menu.Text(kLanguageText) == std::string(kSpanish) + " *" &&
            menu.options->ActiveLanguage() == Language::English,
        "accept writes once and marks the restart");
  Check(menu.Press(kLanguageButton, kAccept) == kConsume && menu.saves == 1,
        "accept again writes nothing");

  menu.Press(kVideoButton, kAccept);
  menu.Press(kAaButton, kRight);
  Check(menu.Press(kAaButton, kAccept) == kConsume &&
            menu.Saved("N3S5 1920 1080 fxaa fullscreen es on 4") &&
            menu.Text(kLanguageText) == std::string(kSpanish) + " *",
        "saving another row keeps the language and its mark");
  menu.Press(kAaButton, kBack);
  menu.Open();
  Check(menu.Text(kLanguageText) == std::string(kSpanish) + " *", "also after reopening");

  for (const std::uint32_t subtype : {kBack, kUp, kDown}) {
    Check(menu.Press(kLanguageButton, kRight) == kConsume &&
              menu.Text(kLanguageText) == "Italiano",
          "drafted");
    Check(menu.Press(kLanguageButton, subtype) == kPass &&
              menu.Text(kLanguageText) == std::string(kSpanish) + " *",
          "leaving the row drops the draft");
  }

  // The language the game runs in carries no mark.
  menu.Boot(Record("es on 4"), 5);
  Check(menu.Text(kLanguageText) == "Espa\xF1ol" &&
            menu.options->ActiveLanguage() == Language::Spanish,
        "after the restart the mark is gone");
  const struct {
    std::uint32_t id;
    Language language;
  } ids[]{{1, Language::English}, {3, Language::German}, {4, Language::French},
          {5, Language::Spanish}, {6, Language::Italian}, {2, Language::English}};
  for (const auto& entry : ids) {
    menu.Boot(Record("en on 4"), entry.id);
    Check(menu.options->ActiveLanguage() == entry.language, "the booted language");
  }

  // A failed save reads the record again.
  menu.Boot(Record("de on 4"), 3);
  {
    BlockReplace blocked(menu.record);
    menu.Press(kLanguageButton, kRight);
    Check(menu.Press(kLanguageButton, kAccept) == XenosVideoOptionsAction::SaveFailed &&
              menu.Text(kLanguageText) == "Deutsch !" && menu.Saved(Record("de on 4")),
          "a failed save keeps the saved language");
  }
  menu.late = true;
  menu.Press(kLanguageButton, kRight);
  Check(menu.Press(kLanguageButton, kAccept) == XenosVideoOptionsAction::SaveFailed &&
            menu.Text(kLanguageText) == "Fran\xE7" "ais !" &&
            menu.Saved(Record("fr on 4")),
        "a late failure shows what was written");
}

void TestVSyncRow(const fs::path& profile) {
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  constexpr auto kPass = XenosVideoOptionsAction::Pass;
  const struct {
    std::uint32_t language;
    const char* on;
    const char* off;
  } names[]{{1, "On", "Off"},
            {4, "Activ\xE9", "D\xE9sactiv\xE9"},
            {3, "Ein", "Aus"},
            {6, "Attivato", "Disattivato"},
            {5, "Activado", "Desactivado"}};
  Menu menu(profile);
  for (const auto& name : names) {
    menu.Boot("N3S3 1920 1080 off fullscreen", name.language);
    Check(menu.Text(kVSyncText) == name.on, "VSync starts on");
    menu.Press(kVideoButton, kAccept);
    menu.Forget();
    Check(menu.Stays(kVSyncButton, kRight, kVSyncText, name.on), "on is the right end");
    Check(menu.Moves(kVSyncButton, kLeft, kVSyncText, name.off), "off is to the left");
    Check(menu.Stays(kVSyncButton, kLeft, kVSyncText, name.off), "and the left end");
  }

  menu.Boot("N3S3 1920 1080 off fullscreen");
  menu.Press(kVideoButton, kAccept);
  menu.Press(kVSyncButton, kLeft);
  for (const std::uint32_t subtype : {kUp, kDown}) {
    Check(menu.Press(kVSyncButton, subtype) == kPass && menu.Text(kVSyncText) == "On",
          "losing the focus drops the draft");
    menu.Press(kVSyncButton, kLeft);
  }
  Check(menu.vsync.empty() && menu.saves == 0, "a draft applies nothing");
  Check(menu.Press(kVSyncButton, kAccept) == kConsume && menu.saves == 1 &&
            menu.Saved(Record("en off 4")) && menu.vsync == std::vector<bool>{false} &&
            menu.Text(kVSyncText) == "Off" && menu.filters.empty() && menu.modes.empty(),
        "accept saves, applies at once and needs no restart mark");
  Check(menu.Press(kVSyncButton, kAccept) == kConsume && menu.saves == 1 &&
            menu.vsync.size() == 1,
        "accept without a change does nothing");
  menu.Press(kVSyncButton, kRight);
  Check(menu.Press(kVSyncButton, kAccept) == kConsume && menu.Saved(Record("en on 4")) &&
            menu.vsync == std::vector<bool>{false, true},
        "and back");
}

void TestAnisotropicRow(const fs::path& profile) {
  constexpr auto kConsume = XenosVideoOptionsAction::Consume;
  const struct {
    const char* saved;
    Anisotropic level;
    const char* shown;
    int cvar;
  } levels[]{{"off", Anisotropic::Off, "Off", -1},
             {"2", Anisotropic::X2, "2x", 2},
             {"4", Anisotropic::X4, "4x", 3},
             {"8", Anisotropic::X8, "8x", 4},
             {"16", Anisotropic::X16, "16x", 5}};
  Menu menu(profile);
  for (const auto& entry : levels) {
    Check(n3::recomp::XenosAnisotropicOverride(entry.level) == entry.cvar, entry.shown);
    menu.Boot(Record((std::string("en on ") + entry.saved).c_str()));
    Check(menu.Text(kFilterText) == entry.shown, "the saved filter");
    menu.options->ApplySaved(VideoRow::Anisotropic);
    Check(menu.filters == std::vector{entry.level}, "is what boot applies");
  }

  menu.Boot("N3S3 1920 1080 off fullscreen");
  menu.Press(kVideoButton, kAccept);
  menu.Forget();
  Check(menu.Moves(kFilterButton, kRight, kFilterText, "8x") &&
            menu.Moves(kFilterButton, kRight, kFilterText, "16x") &&
            menu.Stays(kFilterButton, kRight, kFilterText, "16x"),
        "16x is the last filter");
  for (const auto* shown : {"8x", "4x", "2x", "Off"})
    Check(menu.Moves(kFilterButton, kLeft, kFilterText, shown), shown);
  Check(menu.Stays(kFilterButton, kLeft, kFilterText, "Off"), "Off is the first");
  Check(menu.filters.empty() && menu.saves == 0, "a draft applies nothing");
  menu.Press(kFilterButton, kBack);
  Check(menu.filters.empty() && menu.Text(kFilterText) == "4x", "and B applies nothing");
  menu.Press(kVideoButton, kAccept);
  menu.Press(kFilterButton, kLeft);
  Check(menu.Press(kFilterButton, kAccept) == kConsume && menu.saves == 1 &&
            menu.Saved(Record("en on 2")) && menu.filters == std::vector{Anisotropic::X2} &&
            menu.vsync.empty() && menu.Text(kFilterText) == "2x",
        "accept saves and applies it");
}

// The record is written first; what does not take effect can be tried again.
void TestApplyFailures(const fs::path& profile) {
  using Action = XenosVideoOptionsAction;
  const struct {
    std::uint32_t button, text, arrow;
    const char* shown;
    const char* record;
    const char* before;
  } rows[]{{kVSyncButton, kVSyncText, kLeft, "Off", "en off 4", "On"},
           {kFilterButton, kFilterText, kRight, "8x", "en on 8", "4x"}};
  Menu menu(profile);
  for (const auto& row : rows) {
    const bool sync = row.button == kVSyncButton;
    const auto applied = [&] { return sync ? menu.vsync.size() : menu.filters.size(); };
    menu.Boot("N3S3 1920 1080 off fullscreen");
    menu.Press(kVideoButton, kAccept);
    menu.take_vsync = menu.take_filter = false;
    menu.Press(row.button, row.arrow);
    Check(menu.Press(row.button, kAccept) == Action::ApplyFailed && applied() == 1 &&
              menu.Saved(Record(row.record)) &&
              menu.Text(row.text) == std::string(row.shown) + " !",
          "a refused application is reported on its row");
    menu.Press(row.button, kBack);
    menu.Open();
    Check(menu.Text(row.text) == std::string(row.shown) + " !", "also after reopening");
    menu.Press(kVideoButton, kAccept);
    Check(menu.Press(row.button, kAccept) == Action::ApplyFailed && applied() == 2 &&
              menu.saves == 1,
          "accept asks again without writing again");
    // The value still in effect carries no mark.
    menu.Press(row.button, row.arrow == kLeft ? kRight : kLeft);
    Check(menu.Text(row.text) == row.before, "the value in effect");
    menu.Press(row.button, kBack);
    menu.Press(kVideoButton, kAccept);
    menu.take_vsync = menu.take_filter = true;
    Check(menu.Press(row.button, kAccept) == Action::Consume && applied() == 3 &&
              menu.saves == 1 && menu.Text(row.text) == row.shown,
          "a retry that is taken clears the mark");

    menu.Boot("N3S3 1920 1080 off fullscreen");
    menu.Press(kVideoButton, kAccept);
    {
      BlockReplace blocked(menu.record);
      menu.Press(row.button, row.arrow);
      Check(menu.Press(row.button, kAccept) == Action::SaveFailed && applied() == 0 &&
                menu.Text(row.text) == std::string(row.before) + " !",
            "nothing is applied that was not saved");
    }
    menu.late = true;
    menu.Press(row.button, row.arrow);
    Check(menu.Press(row.button, kAccept) == Action::SaveFailed && applied() == 1 &&
              menu.Saved(Record(row.record)),
          "a late failure applies what was written");
  }
}

// The command line holds a row: it shows what is in effect and does nothing.
void TestHeldRows(const fs::path& profile) {
  using Action = XenosVideoOptionsAction;
  Menu menu(profile);
  const auto inert = [&](std::uint32_t button, std::uint32_t text, const std::string& shown,
                         const char* saved) {
    menu.Forget();
    for (const std::uint32_t subtype : {kLeft, kRight, kAccept, kLeft, kAccept}) {
      Check(menu.Press(button, subtype) == Action::Consume && menu.Text(text) == shown,
            "a held row consumes the press");
    }
    Check(menu.Silent() && menu.saves == 0 && menu.vsync.empty() && menu.filters.empty() &&
              menu.Saved(saved),
          "without sound, write or application");
  };
  const auto other_row_keeps = [&](const char* record) {
    menu.Press(kVideoButton, kAccept);
    menu.Press(kAaButton, kRight);
    Check(menu.Press(kAaButton, kAccept) == Action::Consume && menu.saves == 1 &&
              menu.Saved(record),
          "another row saves the preference, not the command line");
  };

  const auto held = "N3S5 1920 1080 off fullscreen de off 8";
  menu.Boot(held, 5, [](XenosVideoOptions& options) { options.HoldLanguage(); });
  Check(menu.Text(kLanguageText) == "Espa\xF1ol", "the language in effect, without a mark");
  inert(kLanguageButton, kLanguageText, "Espa\xF1ol", held);
  other_row_keeps("N3S5 1920 1080 fxaa fullscreen de off 8");

  for (const bool on : {true, false}) {
    menu.Boot(held, 3, [on](XenosVideoOptions& options) { options.HoldVSync(on); });
    Check(menu.boot_vsync.empty() && menu.boot_filters == std::vector{Anisotropic::X8},
          "boot applies nothing over the command line");
    menu.Press(kVideoButton, kAccept);
    inert(kVSyncButton, kVSyncText, on ? "Ein" : "Aus", held);
  }
  menu.Boot(held, 3, [](XenosVideoOptions& options) { options.HoldVSync(true); });
  other_row_keeps("N3S5 1920 1080 fxaa fullscreen de off 8");

  const struct {
    int level;
    const char* shown;
  } filters[]{{-1, "Off"}, {0, "Off"}, {1, "1x"}, {2, "2x"}, {3, "4x"},
              {4, "8x"},   {5, "16x"}, {9, "Off"}};
  for (const auto& entry : filters) {
    menu.Boot(held, 3,
              [&](XenosVideoOptions& options) { options.HoldAnisotropic(entry.level); });
    Check(menu.boot_filters.empty() && menu.boot_vsync == std::vector<bool>{false} &&
              menu.Text(kFilterText) == entry.shown,
          entry.shown);
    menu.Press(kVideoButton, kAccept);
    inert(kFilterButton, kFilterText, entry.shown, held);
  }
  menu.Boot(held, 3, [](XenosVideoOptions& options) { options.HoldAnisotropic(1); });
  other_row_keeps("N3S5 1920 1080 fxaa fullscreen de off 8");

  // Without the command line the preferences are there again.
  menu.Boot("N3S5 1920 1080 fxaa fullscreen de off 8", 3);
  Check(menu.Text(kLanguageText) == "Deutsch" && menu.Text(kVSyncText) == "Aus" &&
            menu.Text(kFilterText) == "8x",
        "the saved choices come back");
}

void TestDrawDistanceRow(const fs::path& profile) {
  using n3::recomp::DrawDistanceScale;
  constexpr std::uint32_t kButton = 0x0390100F, kText = 0x0390400E;
  Menu menu(profile);
  menu.Boot("N3S5 1920 1080 off fullscreen en on 4");
  Check(menu.Text(kText) == "1x" && DrawDistanceScale() == 1.0f, "an earlier record draws at 1x");
  menu.Press(kVideoButton, kAccept);
  Check(menu.Stays(kButton, kLeft, kText, "1x") && menu.Moves(kButton, kRight, kText, "1.5x") &&
            menu.Moves(kButton, kRight, kText, "2x") && menu.Stays(kButton, kRight, kText, "2x") &&
            DrawDistanceScale() == 1.0f,
        "three values; arrows alone change nothing in effect");
  Check(menu.Press(kButton, kAccept) == XenosVideoOptionsAction::Consume &&
            menu.Saved("N3S6 1920 1080 off fullscreen en on 4 2 100") && DrawDistanceScale() == 2.0f &&
            menu.Text(kText) == "2x",
        "accept saves it and takes effect at once");
  menu.Boot("N3S6 1920 1080 off fullscreen en on 4 1.5 125");
  Check(menu.Text(kText) == "1.5x" && DrawDistanceScale() == 1.5f, "the saved value boots");
  menu.Press(kVideoButton, kAccept);
  Check(menu.Moves(kButton, kRight, kText, "2x") &&
            menu.Press(kButton, kAccept) == XenosVideoOptionsAction::Consume &&
            menu.Saved("N3S6 1920 1080 off fullscreen en on 4 2 100"),
        "saving draw distance resets the legacy minimap field to 100");

  // A menu prepared before the row existed keeps the rest of the Video page.
  auto rows = kRowObjects;
  rows.resize(rows.size() - 3);
  menu.screen.Build(0x100000, rows);
  menu.Open();
  Check(menu.page.bound && menu.warnings.empty() &&
            menu.Press(kVideoButton, kAccept) == XenosVideoOptionsAction::Consume && menu.page.video,
        "an older menu still opens Video");
  rows.push_back(0x0390400E);
  menu.screen.Build(0x100000, rows);
  menu.Open();
  Check(!menu.page.bound, "part of the new row is a damaged menu");
}

void TestSettleLanguage(const fs::path& profile) {
  const auto record = profile / "resolution.stable";
  const struct {
    const char* saved;
    std::optional<std::uint32_t> forced;
    std::uint32_t booted;
    const char* shown;
  } table[]{{"N3S5 1920 1080 off fullscreen fr on 4", std::nullopt, 4, "Fran\xE7" "ais"},
            {"N3S5 1920 1080 off fullscreen it on 4", std::nullopt, 6, "Italiano"},
            {"N3S3 1920 1080 off fullscreen", std::nullopt, 1, "English"},
            {"N3S5 1920 1080 off fullscreen fr on 4", 5, 5, "Espa\xF1ol"},
            {"N3S5 1920 1080 off fullscreen fr on 4", 1, 1, "English"}};
  for (const auto& entry : table) {
    Put(record, std::string(entry.saved) + "\n");
    XenosVideoOptions options;
    options.Load(profile);
    // The game reports what the command line asked for until it is told.
    std::uint32_t language = entry.forced.value_or(1);
    std::vector<std::uint32_t> used;
    n3::recomp::SettleXenosLanguage(options, {[&] { return entry.forced; },
                                              [&](std::uint32_t id) {
                                                used.push_back(id);
                                                language = id;
                                              },
                                              [&] { return language; }});
    Check(language == entry.booted && options.Value(VideoRow::Language) == entry.shown &&
              options.Label(VideoRow::Language) == entry.shown,
          entry.saved);
    Check(used == (entry.forced ? std::vector<std::uint32_t>{}
                                : std::vector<std::uint32_t>{entry.booted}),
          "the saved language is used only without the command line");
    options.Handle(kLanguageButton, std::string_view(entry.shown) == "English" ? kRight : kLeft);
    Check((options.Value(VideoRow::Language) == entry.shown) == entry.forced.has_value(),
          "and then the row is held");
    Check(Get(record) == std::string(entry.saved) + "\n", "booting writes nothing");
  }
}

void TestSettleVSync(const fs::path& profile) {
  constexpr auto kD3d = "gpu.d3d12.allow_tearing";
  constexpr auto kImmediate = "gpu.vulkan.allow_present_mode_immediate";
  constexpr auto kMailbox = "gpu.vulkan.allow_present_mode_mailbox";
  constexpr auto kRelaxed = "gpu.vulkan.allow_present_mode_fifo_relaxed";
  constexpr auto kTearing = "gpu.present_allow_tearing";
  const auto record = profile / "resolution.stable";
  struct Case {
    const char* name;
    XenosBackend backend;
    std::vector<std::pair<std::string, bool>> command_line;
    bool saved;
    const char* shown;  // On or Off
    bool held;
  };
  const Case table[]{
      {"d3d12 saved on", XenosBackend::D3D12, {}, true, "On", false},
      {"d3d12 saved off", XenosBackend::D3D12, {}, false, "Off", false},
      {"d3d12 chain denied", XenosBackend::D3D12, {{kD3d, false}}, false, "On", true},
      {"d3d12 chain allowed", XenosBackend::D3D12, {{kD3d, true}}, true, "Off", true},
      {"d3d12 policy denied", XenosBackend::D3D12, {{kTearing, false}}, false, "On", true},
      {"d3d12 policy allowed", XenosBackend::D3D12, {{kTearing, true}}, true, "Off", true},
      {"d3d12 both", XenosBackend::D3D12, {{kD3d, false}, {kTearing, true}}, false, "On", true},
      {"d3d12 ignores vulkan", XenosBackend::D3D12, {{kImmediate, false}}, true, "On", false},
      {"vulkan saved on", XenosBackend::Vulkan, {}, true, "On", false},
      {"vulkan saved off", XenosBackend::Vulkan, {}, false, "Off", false},
      {"vulkan no immediate", XenosBackend::Vulkan, {{kImmediate, false}}, true, "Off", true},
      {"vulkan no mailbox", XenosBackend::Vulkan, {{kMailbox, false}}, true, "Off", true},
      {"vulkan no relaxed", XenosBackend::Vulkan, {{kRelaxed, false}}, true, "Off", true},
      {"vulkan no tearing mode", XenosBackend::Vulkan, {{kImmediate, false}, {kRelaxed, false}},
       false, "On", true},
      {"vulkan policy denied", XenosBackend::Vulkan, {{kTearing, false}}, false, "On", true},
      {"vulkan ignores d3d12", XenosBackend::Vulkan, {{kD3d, false}}, false, "Off", false}};
  for (const auto& entry : table) {
    Put(record, std::string("N3S5 1920 1080 off fullscreen en ") + (entry.saved ? "on" : "off") +
                    " 4\n");
    // The SDK's defaults, then what the command line says.
    std::unordered_map<std::string, bool> values{
        {kD3d, true}, {kImmediate, true}, {kMailbox, true}, {kRelaxed, true}, {kTearing, true}};
    std::set<std::string> command_line;
    for (const auto& [name, value] : entry.command_line) {
      values[name] = value;
      command_line.insert(name);
    }
    std::vector<bool> writes;
    XenosVideoOptions options;
    options.Load(profile);
    const bool settled = n3::recomp::SettleXenosVSync(
        options, entry.backend,
        {[&](std::string_view name) { return command_line.contains(std::string(name)); },
         [&](std::string_view name) { return values.at(std::string(name)); },
         [&](bool tearing) {
           writes.push_back(tearing);
           return true;
         }});
    Check(settled && options.Label(VideoRow::VSync) == entry.shown, entry.name);
    // The host writes only its own permission, and none when the row is held.
    Check(writes == (entry.held ? std::vector<bool>{} : std::vector<bool>{!entry.saved}),
          std::string("writes: ") + entry.name);
    options.Handle(kVSyncButton, std::string_view(entry.shown) == "On" ? kLeft : kRight);
    Check((options.Value(VideoRow::VSync) == entry.shown) == entry.held,
          std::string("held: ") + entry.name);
  }

  // A policy that is not taken at boot is marked, and accept asks again.
  Put(record, "N3S5 1920 1080 off fullscreen en on 4\n");
  XenosVideoOptions options;
  options.Load(profile);
  bool take = false;
  std::vector<bool> writes;
  Check(!n3::recomp::SettleXenosVSync(options, XenosBackend::D3D12,
                                      {[](std::string_view) { return false; },
                                       [](std::string_view) { return true; },
                                       [&](bool tearing) {
                                         writes.push_back(tearing);
                                         return take;
                                       }}) &&
            options.Label(VideoRow::VSync) == "On !",
        "a refused boot policy is marked");
  take = true;
  Check(options.Handle(kVSyncButton, kAccept) == XenosVideoOptionsAction::Consume &&
            options.Label(VideoRow::VSync) == "On" && writes == std::vector<bool>{false, false},
        "accept applies it");
}

void TestSettleAnisotropic(const fs::path& profile) {
  const auto record = profile / "resolution.stable";
  const struct {
    const char* saved;
    int written;
  } table[]{{"off", -1}, {"2", 2}, {"4", 3}, {"8", 4}, {"16", 5}};
  for (const auto& entry : table) {
    Put(record, std::string("N3S5 1920 1080 off fullscreen en on ") + entry.saved + "\n");
    XenosVideoOptions options;
    options.Load(profile);
    std::vector<int> writes;
    Check(n3::recomp::SettleXenosAnisotropic(options, {[] { return false; }, [] { return 3; },
                                                       [&](int level) {
                                                         writes.push_back(level);
                                                         return true;
                                                       }}) &&
              writes == std::vector<int>{entry.written},
          entry.saved);
  }
  // The command line holds it, whatever value it gave.
  const struct {
    int level;
    const char* shown;
  } held[]{{-1, "Off"}, {0, "Off"}, {1, "1x"}, {2, "2x"}, {3, "4x"}, {4, "8x"}, {5, "16x"}};
  for (const auto& entry : held) {
    Put(record, "N3S5 1920 1080 off fullscreen en on 16\n");
    XenosVideoOptions options;
    options.Load(profile);
    std::vector<int> writes;
    n3::recomp::SettleXenosAnisotropic(options, {[] { return true; }, [&] { return entry.level; },
                                                 [&](int written) {
                                                   writes.push_back(written);
                                                   return true;
                                                 }});
    options.Handle(kFilterButton, kLeft);
    options.Handle(kFilterButton, kAccept);
    Check(writes.empty() && options.Value(VideoRow::Anisotropic) == entry.shown &&
              Get(record) == "N3S5 1920 1080 off fullscreen en on 16\n",
          "a command line filter is neither written nor saved");
  }
}

int main() {
  const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto profile = fs::temp_directory_path() / ("n3-xenos-options-" + std::to_string(id));
  fs::create_directory(profile);
  int result = 0;
  try {
    using n3::recomp::FindXenosResolutionValue;
    std::unordered_map<std::uint32_t, std::uint32_t> words{
        {0x2008, 0x03900000}, {0x2024, 0x3000},
        {0x3000, 0x3010}, {0x3010, 0x3020}, {0x3018, 0x4000},
        {0x3020, 0x3000}, {0x3028, 0x5000}, {0x4008, 0x03901008},
        {0x5008, 0x03904008}};
    const auto read = [&](std::uint32_t address) {
      const auto found = words.find(address);
      return found == words.end() ? 0u : found->second;
    };
    Check(FindXenosResolutionValue(0x2000, read) == 0x5000, "find native TEXT in options");
    words[0x3020] = 0x3020;
    Check(FindXenosResolutionValue(0x2000, read) == 0, "reject a cyclic list");
    words[0x3020] = 0x3000;
    words[0x4008] = 0x03901007;
    Check(FindXenosResolutionValue(0x2000, read) == 0, "require the resolution button");
    Check(FindXenosResolutionValue(0x3000, read) == 0, "reject unrelated layers");

    TestGuestCall();
    TestRowSearch();
    TestRowRouting(profile);
    TestRowRepaint(profile);
    TestEditSound(profile);
    TestDisplayModeRow(profile);
    TestForcedDisplayMode(profile);
    TestDisplayModeFailures(profile);
    TestUnreadableProfile(profile);
    TestAcceptRereadsFirst(profile);
    TestDisplayModeText(profile);
    TestDisplayModeLanguages(profile);
    TestSwapEffect(profile);
    TestBootFullscreen(profile);
    TestUiDisplayModeQueue(profile);
    TestPageNavigation(profile);
    TestPageDamage(profile);
    TestPageKeepsGameBits(profile);
    TestPageBackWithoutRestore(profile);
    TestPageProtection(profile);
    TestLanguageNames(profile);
    TestLanguageRow(profile);
    TestVSyncRow(profile);
    TestAnisotropicRow(profile);
    TestDrawDistanceRow(profile);
    TestApplyFailures(profile);
    TestHeldRows(profile);
    TestSettleLanguage(profile);
    TestSettleVSync(profile);
    TestSettleAnisotropic(profile);
    fs::remove(profile / "resolution.stable");
    TestGameRoot(profile);

    constexpr auto row = 0x03901008u;
    constexpr auto left = 8u, right = 9u, accept = 0u;
    const auto boots = [&](XenosVideoOptions& options, int scale, const char* label,
                           Resolution output) {
      return options.Load(profile) == scale && options.Label() == label &&
             options.ActiveOutput() == output;
    };
    {
      XenosVideoOptions options;
      Check(boots(options, 2, "1080p", {1920, 1080}), "new profile boots at 1080p, 2x");
      Check(options.Handle(row, left) == XenosVideoOptionsAction::Consume &&
                options.Label() == "720p", "720p is left of the default");
      options.Handle(row, left);
      Check(options.Label() == "720p", "left boundary");
      Check(options.Handle(0, 1) == XenosVideoOptionsAction::Pass &&
                options.Label() == "1080p", "back cancels draft and passes through");
      Check(options.Handle(0x03901007, right) == XenosVideoOptionsAction::Pass,
            "original contrast row passes through");
      options.Handle(row, right);
      Check(options.Label() == "1440p", "1440p follows 1080p");
      options.Handle(row, right);
      options.Handle(row, right);
      Check(options.Label() == "4K", "right boundary");
      options.Handle(row, accept);
      Check(options.Label() == "4K *", "accepted mode is pending restart");
      Check(options.ActiveOutput() == Resolution{1920, 1080}, "the window waits for a restart");
      options.Open();
      Check(options.Label() == "4K *", "reopening shows the saved choice");
      XenosVideoOptions other;
      Check(other.Load(profile) == 0, "concurrent profile writer is excluded");
    }
    // Choose each remaining value and boot with it.
    {
      XenosVideoOptions options;
      Check(boots(options, 3, "4K", {3840, 2160}), "accepted 4K is active on next boot");
      options.Handle(row, left);
      options.Handle(row, accept);
    }
    {
      XenosVideoOptions options;
      Check(boots(options, 2, "1440p", {2560, 1440}), "accepted 1440p is active on next boot");
      options.Handle(row, left);
      options.Handle(row, accept);
    }
    {
      XenosVideoOptions options;
      Check(boots(options, 2, "1080p", {1920, 1080}), "accepted 1080p is active on next boot");
      options.Handle(row, left);
      options.Handle(row, accept);
    }
    {
      XenosVideoOptions options;
      Check(boots(options, 1, "720p", {1280, 720}), "accepted 720p is active on next boot");
    }
    // Choices saved by earlier builds keep their meaning.
    const struct { const char* saved; int scale; const char* label; Resolution output; } old[]{
        {"1280 720", 1, "720p", {1280, 720}},
        {"1920 1080", 2, "1080p", {1920, 1080}},
        {"2560 1440", 2, "1440p", {2560, 1440}},
        {"3840 2160", 3, "4K", {3840, 2160}},
        {"640 480", 2, "1080p", {1920, 1080}}};
    for (const auto& choice : old) {
      std::ofstream(profile / "resolution.stable") << "N3S1 " << choice.saved << "\n";
      XenosVideoOptions options;
      Check(boots(options, choice.scale, choice.label, choice.output) &&
                options.ActiveAA() == AntiAliasing::Off,
            choice.saved);
    }
    TestVideoTable(profile);
    TestVideoDrafts(profile);
    TestVideoSaveFailures(profile);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    result = 1;
  }
  fs::remove_all(profile);
  return result;
}

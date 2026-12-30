#pragma once

#ifdef N3_VULKAN_MISSION_LIVE

#include "control.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

namespace n3::fps60::mission_ui {

inline constexpr uint32_t kUpdateReturn = 0x8223D7F4;
inline constexpr uint32_t kManagerTable = 0x825DA32C;
inline constexpr uint32_t kManagerVtable = 0x8204A740;
inline constexpr uint32_t kFocus = 0x82B47674;
inline constexpr uint32_t kInputSequence = 0x82B47684;
inline constexpr uint32_t kTitleInputMask = 0x82B4769C;
inline constexpr uint32_t kGameData = 0x82B5A4E8;
inline constexpr uint32_t kCampaign = kGameData + 4184;
inline constexpr uint32_t kStage = kGameData + 4224;
inline constexpr uint32_t kCharacterAvailability = 0x825DA1D0;
inline constexpr uint32_t kUnknown = UINT32_MAX;

// 82180EF0 dispatches on (mode - 1), but the UI owner and modal source
// retain the original mode. Event 46 opens mode 24 (dispatch index 23).
inline constexpr uint32_t kModal = 1, kTitle = 4, kCharacter = 5, kPause = 24;
inline constexpr uint32_t kMessageBox = 0x00B00000, kYes = 0x00B01003, kNo = 0x00B01001;
inline constexpr uint32_t kTitle0 = 0x00300000, kTitle1 = 0x01900000, kTitle2 = 0x02900000;
inline constexpr uint32_t kTitleStart = 0x01901001, kSelectCharacter = 0x02901001;
inline constexpr uint32_t kCharacterLayer = 0x00500000, kCharacterControl = 0x00501001;
inline constexpr uint32_t kPauseLayer = 0x01E00000, kQuitMission = 0x01E01008;
inline constexpr uint32_t kDisabled = 0x10;
inline constexpr int64_t kSampleIntervalNs = 50'000'000;
inline constexpr int64_t kHeartbeatNs = 250'000'000;

// Status refers to the active manager and its stack, independently of phase validity.
enum class ManagerStatus : uint32_t {
  Ready,
  IndexUnreadable,
  IndexOutOfRange,
  SlotUnreadable,
  NoManager,
  VtableUnreadable,
  UnexpectedVtable,
  StackInvalid,
  StackEmpty,
  OwnerInvalid,
};

inline const char* ReportDirectory() noexcept {
  static const char* const directory = []() noexcept -> const char* {
    const int saved_errno = errno;
    const char* watch = std::getenv("N3_VK_UI_WATCH");
    const char* report = watch && std::strcmp(watch, "1") == 0 ? std::getenv("N3_VK_REPORT") : nullptr;
    errno = saved_errno;
    return report && *report == '/' ? report : nullptr;
  }();
  return directory;
}

struct Snapshot {
  uint32_t game = kUnknown, mission = kUnknown, phase_flags = kUnknown;
  uint32_t campaign = kUnknown, stage = kUnknown;
  uint32_t menu = kUnknown, layer = 0, focus = 0, focus_enabled = 0, pressable = 0;
  uint32_t character = kUnknown;
  uint32_t modal_type = kUnknown, modal_source = kUnknown, ui_state = kUnknown;
  uint32_t focus_response = kUnknown, response = kUnknown;
  uint32_t manager_slot = kUnknown;
  ManagerStatus manager_status = ManagerStatus::IndexUnreadable;
  bool operator==(const Snapshot&) const = default;
};

template <class Reader>
bool WordAt(const Reader& read, uint32_t object, unsigned offset, uint32_t& value) {
  return object && read.Word(uint64_t{object} + offset, value);
}

template <class Reader>
uint32_t ReadManager(const Reader& read, Snapshot& row) {
  if (!read.Word(kManagerTable + 4, row.manager_slot)) return 0;
  // The RC3 UI batch walks 64 slots from +60 through +312.
  if (row.manager_slot >= 64) {
    row.manager_status = ManagerStatus::IndexOutOfRange;
    return 0;
  }
  uint32_t manager, vtable;
  if (!read.Word(kManagerTable + 60 + 4 * row.manager_slot, manager)) {
    row.manager_status = ManagerStatus::SlotUnreadable;
    return 0;
  }
  if (!manager) {
    row.manager_status = ManagerStatus::NoManager;
    return 0;
  }
  if (!read.Word(manager, vtable)) {
    row.manager_status = ManagerStatus::VtableUnreadable;
    return 0;
  }
  if (vtable != kManagerVtable) {
    row.manager_status = ManagerStatus::UnexpectedVtable;
    return 0;
  }
  return manager;
}

// These are the skip conditions of the guest input batch, independent of scene reporting.
template <class Reader>
bool InputBatchOpen(const Reader& read) {
  uint32_t input_slot, sequence;
  if (!read.Word(kManagerTable + 40, input_slot)) return false;
  if (input_slot != kUnknown) {
    uint32_t input;
    uint8_t enabled, suspended;
    if (input_slot >= 64 || !read.Word(kManagerTable + 60 + 4 * input_slot, input) ||
        !input || !read.Byte(uint64_t{input} + 8, enabled)) return false;
    if (enabled && (!read.Byte(uint64_t{input} + 1081, suspended) || suspended == 1)) {
      return false;
    }
  }
  uint8_t suspended;
  return read.Word(kInputSequence, sequence) &&
         (!sequence || (read.Byte(uint64_t{sequence} + 52, suspended) && suspended != 1));
}

template <class Reader>
bool TitleMenuInputOpen(const Reader& read) {
  uint8_t bypass;
  uint32_t player_slot, mask;
  if (!read.Byte(kGameData + 4812, bypass)) return false;
  if (bypass) return true;
  if (!read.Word(kGameData + 4180, player_slot)) return false;
  return player_slot == kUnknown ||
         (player_slot < 32 && read.Word(kTitleInputMask, mask) && !(mask & (uint32_t{1} << player_slot)));
}

template <class Reader>
uint32_t FocusLayer(const Reader& read, uint32_t focus, uint32_t id) {
  const uint32_t layer_id = id & 0xFFFF0000u;
  if (layer_id != kPauseLayer && layer_id != kTitle0 && layer_id != kTitle1 &&
      layer_id != kTitle2 && layer_id != kMessageBox && layer_id != kCharacterLayer) return 0;
  uint32_t control = focus;
  for (unsigned depth = 0; depth < 8; ++depth) {
    uint32_t current_id, parent;
    if (!WordAt(read, control, 8, current_id) || (current_id & 0xFFFF0000u) != layer_id) return 0;
    if (current_id == layer_id) return control;
    if (!WordAt(read, control, 56, parent) || !parent || parent == control) return 0;
    control = parent;
  }
  return 0;
}

template <class Reader>
void ReadModal(const Reader& read, uint32_t owner, uint32_t stack_first, uint32_t modal_entry,
               uint32_t focus, uint32_t focus_layer, Snapshot& row) {
  uint32_t layer, id, bound, source, choices;
  if (!WordAt(read, owner, 40, layer) || !WordAt(read, layer, 8, id) || id != kMessageBox ||
      !WordAt(read, layer, 176, bound) || bound != owner) return;

  row.layer = id;
  if (!WordAt(read, owner, 56, row.modal_type) || !WordAt(read, layer, 180, choices)) return;
  // The reply is dispatched to the live stack owner stored at +48. +44 is the game state.
  if (WordAt(read, owner, 48, source) && source && source != owner) {
    for (uint32_t entry = stack_first; entry < modal_entry; entry += 4) {
      uint32_t candidate;
      if (!read.Word(entry, candidate)) break;
      if (candidate != source) continue;
      uint32_t mode;
      if (WordAt(read, candidate, 8, mode) && mode <= 30) row.modal_source = mode;
      break;
    }
  }

  // State 3 follows a choice. State 4 has queued the reply, if the modal is still on the stack.
  if (row.ui_state == 3 || row.ui_state == 4) WordAt(read, layer, 184, row.response);
  if (focus_layer != layer || choices != 2 || (row.focus != kYes && row.focus != kNo) ||
      !WordAt(read, focus, 104, row.focus_response)) return;
  const uint32_t expected = row.focus == kYes ? 6 : 3;
  const bool expected_dialog = (row.modal_type == 1 && row.modal_source == kPause) ||
                               (row.modal_type == 0 && row.modal_source == kCharacter);
  row.pressable = row.focus_enabled && expected_dialog && row.ui_state == 2 &&
                  row.focus_response == expected;
}

template <class Reader>
Snapshot ReadUi(const Reader& read, const Phase& phase, bool phase_valid) {
  Snapshot row;
  if (phase_valid) {
    row.game = phase.mode;
    row.mission = phase.state;
    row.phase_flags = phase.flags;
  }
  read.Word(kCampaign, row.campaign);
  read.Word(kStage, row.stage);

  const uint32_t manager = ReadManager(read, row);
  if (!manager) return row;
  uint32_t first, end, owner;
  if (!WordAt(read, manager, 20, first) || !WordAt(read, manager, 24, end) ||
      (first & 3) || (end & 3) || end < first || end - first > 32 * 4 || (!first && end)) {
    row.manager_status = ManagerStatus::StackInvalid;
    return row;
  }
  if (first == end) {
    row.manager_status = ManagerStatus::StackEmpty;
    return row;
  }
  if (!read.Word(end - 4, owner) || !WordAt(read, owner, 8, row.menu) || row.menu > 30) {
    row.menu = kUnknown;
    row.manager_status = ManagerStatus::OwnerInvalid;
    return row;
  }
  row.manager_status = ManagerStatus::Ready;
  WordAt(read, owner, 16, row.ui_state);

  if (row.menu != kModal && row.menu != kPause && row.menu != kTitle && row.menu != kCharacter) {
    return row;
  }

  uint32_t focus = 0, flags;
  if (read.Word(kFocus, focus) && WordAt(read, focus, 8, row.focus) &&
      WordAt(read, focus, 68, flags)) {
    row.focus_enabled = (flags & kDisabled) == 0;
  }
  const uint32_t focus_layer = FocusLayer(read, focus, row.focus);

  uint32_t bound;
  switch (row.menu) {
    case kModal:
      ReadModal(read, owner, first, end - 4, focus, focus_layer, row);
      break;
    case kPause:
      if (WordAt(read, focus_layer, 8, row.layer) && row.layer == kPauseLayer &&
          WordAt(read, focus_layer, 176, bound) && bound == owner) {
        // Quit uses its own button dispatch. The pause state guard belongs to resume.
        row.pressable = row.focus_enabled && row.focus == kQuitMission;
      } else {
        row.layer = 0;
      }
      break;
    case kTitle:
      if (!WordAt(read, focus_layer, 8, row.layer)) break;
      switch (row.layer) {
        case kTitle0:
          if (!WordAt(read, owner, 60, bound) || bound != focus_layer) row.layer = 0;
          break;
        case kTitle1: {
          uint8_t started;
          if (WordAt(read, owner, 68, bound) && bound == focus_layer &&
              WordAt(read, focus_layer, 180, bound) && bound == owner) {
            row.pressable = row.focus_enabled && (row.focus == kTitleStart || row.focus == kTitle1) &&
                            read.Byte(uint64_t{focus_layer} + 176, started) && started == 0;
          } else {
            row.layer = 0;
          }
          break;
        }
        case kTitle2: {
          uint8_t active;
          if (WordAt(read, owner, 64, bound) && bound == focus_layer &&
              WordAt(read, focus_layer, 176, bound) && bound == owner) {
            row.pressable = row.focus_enabled && row.focus == kSelectCharacter &&
                            read.Byte(uint64_t{focus_layer} + 180, active) && active != 0 &&
                            TitleMenuInputOpen(read);
          } else {
            row.layer = 0;
          }
          break;
        }
        default:
          row.layer = 0;
      }
      break;
    case kCharacter: {
      uint32_t layer, selection, busy;
      uint8_t available;
      if (WordAt(read, owner, 88, layer) && WordAt(read, layer, 8, row.layer) &&
          row.layer == kCharacterLayer && WordAt(read, layer, 176, bound) && bound == owner) {
        WordAt(read, owner, 68, row.character);
        row.pressable = focus_layer == layer && row.focus_enabled &&
                        (row.focus == kCharacterLayer || row.focus == kCharacterControl) &&
                        row.character < 7 &&
                        read.Byte(kCharacterAvailability + 36 * row.character, available) &&
                        available && WordAt(read, owner, 84, selection) && selection == 2 &&
                        WordAt(read, owner, 60, busy) && busy == 0;
      } else {
        row.layer = 0;
      }
      break;
    }
    default:
      break;
  }
  uint32_t focus_layer_id;
  if (!row.layer || !WordAt(read, focus_layer, 8, focus_layer_id) || focus_layer_id != row.layer) {
    row.focus = 0;
    row.focus_enabled = 0;
  }
  if (row.pressable && !InputBatchOpen(read)) row.pressable = 0;
  return row;
}

// QA only. All rows belong to a single game process. Track the title as well
// as the pause menu so a return to the same title can be confirmed.
class Trace {
 public:
  explicit Trace(const char* directory) noexcept {
    try {
      writer_ = std::jthread([this, path = std::string(directory)](std::stop_token stop) {
        Write(path, stop);
      });
    } catch (...) {
      failed_.store(true, std::memory_order_relaxed);
    }
  }

  template <class Sample>
  void Observe(int64_t now, const Sample& sample) {
    if (failed_.load(std::memory_order_relaxed) || rows_ == kMaxRows || now < next_sample_ns_) return;
    next_sample_ns_ = now + kSampleIntervalNs;
    const auto next = written_.load(std::memory_order_relaxed);
    if (next - read_.load(std::memory_order_acquire) >= queue_.size()) {
      ++dropped_;
      return;
    }
    const Snapshot state = sample();
    if (rows_ && state == previous_ && dropped_ == reported_drops_ && now - last_ns_ < kHeartbeatNs) {
      return;
    }
    queue_[next % queue_.size()] = {now, state, dropped_};
    written_.store(next + 1, std::memory_order_release);
    previous_ = state;
    last_ns_ = now;
    reported_drops_ = dropped_;
    ++rows_;
  }

 private:
  struct Record {
    int64_t ns;
    Snapshot state;
    unsigned dropped;
  };
  static constexpr unsigned kMaxRows = 16384;

  static bool Print(std::FILE* file, const Record& record, unsigned seq) {
    const auto& s = record.state;
    return std::fprintf(file, "%" PRId64 ",%u,%" PRIu32 ",%" PRIu32 ",%" PRIu32 ","
                        "%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%08" PRIx32 ",%08" PRIx32 ","
                        "%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ","
                        "%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%u\n",
                        record.ns, seq, s.game, s.mission, s.phase_flags, s.campaign, s.stage,
                        s.menu, s.layer, s.focus, s.focus_enabled, s.pressable, s.character,
                        s.modal_type, s.modal_source, s.ui_state, s.focus_response, s.response,
                        s.manager_slot, static_cast<uint32_t>(s.manager_status), record.dropped) >= 0;
  }

  void Write(const std::string& directory, std::stop_token stop) noexcept {
    std::FILE* file = nullptr;
    try {
      const auto filename = (std::filesystem::path(directory) / "ui_watch.csv").string();
      file = std::fopen(filename.c_str(), "wx");
      if (!file) {
        const int error = errno;
        std::fprintf(stderr, "N3 UI watch: open failed (errno %d)\n", error);
      }
    } catch (...) {
      std::fputs("N3 UI watch: report path unavailable\n", stderr);
    }
    if (file) {
      bool ok = std::fputs("mono_ns,seq,game,mission,phase_flags,campaign,stage,menu,layer,focus,"
                           "focus_enabled,pressable,character,modal_type,modal_source,ui_state,"
                           "focus_response,response,manager_slot,manager_status,dropped\n", file) >= 0 &&
                std::fflush(file) == 0;
      unsigned next = 0;
      while (ok) {
        const auto end = written_.load(std::memory_order_acquire);
        const bool changed = next != end;
        for (; ok && next != end; ++next) ok = Print(file, queue_[next % queue_.size()], next + 1);
        read_.store(next, std::memory_order_release);
        if (ok && changed) ok = std::fflush(file) == 0;
        if (stop.stop_requested() || next == kMaxRows) break;
        if (ok) std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      if (std::fclose(file) != 0 || !ok) std::fputs("N3 UI watch: report write failed\n", stderr);
    }
    failed_.store(true, std::memory_order_relaxed);
  }

  // The game update thread is the only producer. The writer touches only these records.
  std::array<Record, 64> queue_{};
  std::atomic<unsigned> written_{0}, read_{0};
  std::atomic<bool> failed_{false};
  Snapshot previous_{};
  int64_t last_ns_ = 0, next_sample_ns_ = 0;
  unsigned rows_ = 0, dropped_ = 0, reported_drops_ = 0;
  std::jthread writer_;
};

template <class Sample>
void Observe(const char* directory, int64_t now, const Sample& sample) {
  static Trace trace{directory};
  trace.Observe(now, sample);
}

}  // namespace n3::fps60::mission_ui

#endif  // N3_VULKAN_MISSION_LIVE

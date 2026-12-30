#pragma once

// What the player reads about the Vulkan campaign: that it is being prepared, or
// why the game cannot go on without it. Only the standard library; the preparation
// has its own window and a scene that fails is told over the game's.

#include "recomp/campaign_preparer.h"
#include "settings/file_restart_journal.h"

#include <cstdint>
#include <optional>
#include <string>

namespace n3::recomp {

enum class SceneNotice {
  Preparing, NoPython, NoSpace, NotPrepared, NotStarted, OldDriver, MapNotLoaded, DamagedData,
  Count
};

struct SceneNoticeText {
  const char* title;
  const char* body;
};
// UTF-8 with Latin-1 letters only: the fonts the notices use have no others.
SceneNoticeText SceneNoticeWords(SceneNotice notice, settings::Language language);
// The maps ready so far: "12 of 36".
std::string CampaignProgressText(int done, settings::Language language);

// What the buttons do.
enum class SceneNoticeHint { Leave, LeaveAgain, RetryOrLeave, Close };
const char* SceneNoticeHintText(SceneNoticeHint hint, settings::Language language);

// The notice of a preparation that failed; none when it did not.
std::optional<SceneNotice> NoticeOf(CampaignFault fault);
// Of a scene that failed, by the cause n3_scene_bind_failure is given.
constexpr SceneNotice NoticeOfSceneFailure(std::uint32_t cause) {
  switch (cause) {
    case 1: return SceneNotice::OldDriver;
    case 3: return SceneNotice::MapNotLoaded;
    case 4: return SceneNotice::DamagedData;
    default: return SceneNotice::NotStarted;
  }
}

// Whether a button closes a notice, asked on every frame.
class SceneNoticeGate {
 public:
  // `seconds` since the first frame; `pressed` while a closing button is down.
  bool Closes(double seconds, bool pressed) {
    const bool pressed_now = pressed && !held_;
    held_ = pressed;
    return pressed_now && seconds >= 0.5;
  }

 private:
  bool held_ = true;  // A button down since before the first frame closes nothing.
};

// Whether the player means to leave the preparation, which throws it away: two
// presses. Steam can give one press through two pads, so not both at once.
class LeaveConfirmation {
 public:
  bool Press(double seconds) {
    const bool confirmed = Asking(seconds) && seconds - first_ >= 0.4;
    if (!Asking(seconds)) first_ = seconds;
    return confirmed;
  }
  bool Asking(double seconds) const { return first_ >= 0 && seconds - first_ < 5.0; }

 private:
  double first_ = -1;
};

}  // namespace n3::recomp

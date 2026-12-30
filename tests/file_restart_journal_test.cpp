#include "block_replace.h"
#include "deny_read.h"
#include "settings/file_restart_journal.h"
#include "settings/resolution_profile_lock.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace n3::settings;
namespace fs = std::filesystem;

namespace {

constexpr Resolution k720p{1280, 720};
constexpr Resolution k1080p{1920, 1080};
constexpr Resolution k1440p{2560, 1440};
constexpr Resolution k4k{3840, 2160};

void Put(const fs::path& path, const std::string& text) {
  std::ofstream(path, std::ios::binary) << text;
}

std::string Get(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool Holds(FileRestartJournal& disk, Resolution output, AntiAliasing aa) {
  const auto read = disk.LoadStable();
  return read.status == JournalStatus::Present && read.resolution == output && read.aa == aa;
}

// The resolution-only writer must not drop an AA choice it could not read.
void TestUnreadableRecord(const fs::path& path) {
  if (!DenyRead::Works()) return;
  const auto record = path / "resolution.stable";
  FileRestartJournal disk(path, {k1080p, k1440p});
  assert(disk.SaveStableVideo(k1080p, AntiAliasing::Fxaa));
  {
    DenyRead denied(record);
    assert(disk.LoadStable().status == JournalStatus::IoError);
    assert(!disk.SaveStable(k1440p));
  }
  assert(Get(record) == "N3S2 1920 1080 fxaa\n");

  // The old trial's recovery keeps its journal until the record can be read.
  {
    RestartResolutionTrial trial(disk);
    assert(trial.Prepare(k1080p, k1440p));
    assert(trial.OnBoot(k1080p, 0).needs_confirmation);
  }
  {
    DenyRead denied(record);
    RestartResolutionTrial trial(disk);
    assert(!trial.OnBoot(k1080p, 0).ok);
    assert(disk.Load().status == JournalStatus::Present);
  }
  {
    RestartResolutionTrial trial(disk);
    assert(trial.OnBoot(k1080p, 0).ok);
    assert(Holds(disk, k1080p, AntiAliasing::Fxaa));
    assert(disk.Load().status == JournalStatus::Empty);
  }
  fs::remove(record);
}

void TestVideoRecord(const fs::path& path) {
  const auto record = path / "resolution.stable";
  FileRestartJournal disk(path, {k720p, k1080p, k1440p, k4k});

  // A profile from an earlier build keeps its resolution and is not rewritten.
  Put(record, "N3S1 2560 1440\n");
  assert(Holds(disk, k1440p, AntiAliasing::Off));
  assert(Get(record) == "N3S1 2560 1440\n");

  assert(disk.SaveStableVideo(k1080p, AntiAliasing::Fxaa));
  assert(Get(record) == "N3S2 1920 1080 fxaa\n");
  assert(Holds(disk, k1080p, AntiAliasing::Fxaa));
  assert(disk.SaveStableVideo(k720p, AntiAliasing::Ssaa));
  assert(Get(record) == "N3S2 1280 720 ssaa\n");
  assert(Holds(disk, k720p, AntiAliasing::Ssaa));
  assert(disk.SaveStableVideo(k4k, AntiAliasing::Off));
  assert(Get(record) == "N3S2 3840 2160 off\n");
  assert(Holds(disk, k4k, AntiAliasing::Off));

  for (const char* broken :
       {"N3S2 1920 1080", "N3S2 1920", "N3S2 1920 1080 ss\n", "N3S2 1920 1080 off x\n",
        "N3S2 1920 1080 taa\n", "N3S2 800 600 off\n", "N3S1 1920 1080 fxaa\n",
        "N3S3 1920 1080 off\n",
        // Fields are separate and dimensions are plain digits.
        "N3S2 1920 1080fxaa\n", "N3S1 2560+1440\n", "N3S2 +1920 1080 off\n"}) {
    Put(record, broken);
    const auto read = disk.LoadStable();
    assert(read.status == JournalStatus::Corrupt && !read.resolution);
    assert(read.aa == AntiAliasing::Off);
  }
  // Line endings of a hand-edited record do not matter.
  for (const char* spelled : {"N3S2 1920 1080 fxaa", "N3S2 1920 1080 fxaa\r\n"}) {
    Put(record, spelled);
    assert(Holds(disk, k1080p, AntiAliasing::Fxaa));
  }
  // An unreadable record stays an error instead of looking like a new profile.
  fs::remove(record);
  assert(fs::create_directory(record));
  {
    const auto read = disk.LoadStable();
    assert(read.status != JournalStatus::Present && read.status != JournalStatus::Empty);
    assert(!read.resolution);
  }
  fs::remove(record);

  // 4K has no supersampled step.
  Put(record, "N3S2 3840 2160 ssaa\n");
  assert(Holds(disk, k4k, AntiAliasing::Off));
  assert(!disk.SaveStableVideo(k4k, AntiAliasing::Ssaa));
  assert(!disk.SaveStableVideo({800, 600}, AntiAliasing::Off));
  assert(!disk.SaveStableVideo(k1080p, static_cast<AntiAliasing>(3)));
  assert(Get(record) == "N3S2 3840 2160 ssaa\n");

  // The resolution-only writer keeps a compatible AA choice.
  assert(disk.SaveStableVideo(k1080p, AntiAliasing::Ssaa));
  assert(disk.SaveStable(k1440p));
  assert(Get(record) == "N3S2 2560 1440 ssaa\n");
  assert(disk.SaveStable(k4k));
  assert(Get(record) == "N3S2 3840 2160 off\n");
  assert(disk.SaveStableVideo(k4k, AntiAliasing::Fxaa));
  assert(disk.SaveStable(k720p));
  assert(Get(record) == "N3S2 1280 720 fxaa\n");
  // Over an old record, an empty profile or a broken record it keeps the old format.
  Put(record, "N3S1 1920 1080\n");
  assert(disk.SaveStable(k720p));
  assert(Get(record) == "N3S1 1280 720\n");
  fs::remove(record);
  assert(disk.SaveStable(k1080p));
  assert(Get(record) == "N3S1 1920 1080\n");
  Put(record, "N3S2 1920 1080");
  assert(disk.SaveStable(k720p));
  assert(Get(record) == "N3S1 1280 720\n");

  // A failed replacement leaves the whole previous pair.
  assert(disk.SaveStableVideo(k1080p, AntiAliasing::Fxaa));
  {
    BlockReplace blocked(record);
    assert(!disk.SaveStableVideo(k1440p, AntiAliasing::Ssaa));
    assert(!disk.SaveStable(k1440p));
    assert(Holds(disk, k1080p, AntiAliasing::Fxaa));
#ifndef _WIN32
    assert(blocked.refused() == 2);
#endif
  }
  assert(Get(record) == "N3S2 1920 1080 fxaa\n");

  // The old trial's confirmation and recovery work on top of the new record.
  struct Case { AntiAliasing before; AntiAliasing at_4k; };
  for (const auto& value : {Case{AntiAliasing::Fxaa, AntiAliasing::Fxaa},
                            Case{AntiAliasing::Ssaa, AntiAliasing::Off}}) {
    assert(disk.SaveStableVideo(k1080p, value.before));
    {
      RestartResolutionTrial trial(disk);
      assert(trial.Prepare(k1080p, k1440p));
      assert(trial.OnBoot(k1080p, 0).needs_confirmation);
    }
    {
      // The candidate was never confirmed: recovery restores the previous pair.
      RestartResolutionTrial trial(disk);
      assert(trial.OnBoot(k1080p, 0).resolution == k1080p);
      assert(Holds(disk, k1080p, value.before));
    }
    {
      RestartResolutionTrial trial(disk);
      assert(trial.Prepare(k1080p, k4k));
      assert(trial.OnBoot(k1080p, 0).needs_confirmation);
      assert(trial.BeginConfirmation(1));
      assert(trial.Confirm(2));
      assert(Holds(disk, k4k, value.at_4k));
      assert(disk.Load().status == JournalStatus::Empty);
    }
  }
  fs::remove(record);
}

constexpr auto kFull = DisplayMode::Fullscreen;
constexpr auto kWindow = DisplayMode::Windowed;

bool Holds(FileRestartJournal& disk, Resolution output, AntiAliasing aa, DisplayMode mode) {
  return Holds(disk, output, aa) && disk.LoadStable().display_mode == mode;
}

void TestDisplayModeRecord(const fs::path& path) {
  const auto record = path / "resolution.stable";
  FileRestartJournal disk(path, {k720p, k1080p, k1440p, k4k});

  // A new profile and earlier records start fullscreen, and reading writes nothing.
  fs::remove(record);
  {
    const auto read = disk.LoadStable();
    assert(read.status == JournalStatus::Empty && !read.resolution);
    assert(read.display_mode == kFull);
    assert(!fs::exists(record));
  }
  struct Old { const char* text; AntiAliasing aa; };
  for (const auto& old : {Old{"N3S1 2560 1440\n", AntiAliasing::Off},
                          Old{"N3S2 2560 1440 fxaa\n", AntiAliasing::Fxaa}}) {
    Put(record, old.text);
    const auto written = fs::last_write_time(record) - std::chrono::hours(1);
    fs::last_write_time(record, written);
    assert(Holds(disk, k1440p, old.aa, kFull));
    assert(Get(record) == old.text && fs::last_write_time(record) == written);
  }

  assert(disk.SaveStableVideo(k1080p, AntiAliasing::Fxaa, kWindow));
  assert(Get(record) == "N3S3 1920 1080 fxaa windowed\n");
  assert(Holds(disk, k1080p, AntiAliasing::Fxaa, kWindow));
  assert(disk.SaveStableVideo(k720p, AntiAliasing::Ssaa, kFull));
  assert(Get(record) == "N3S3 1280 720 ssaa fullscreen\n");
  assert(Holds(disk, k720p, AntiAliasing::Ssaa, kFull));
  for (const char* spelled :
       {"N3S3 1920 1080 off windowed", "N3S3 1920 1080 off windowed\r\n"}) {
    Put(record, spelled);
    assert(Holds(disk, k1080p, AntiAliasing::Off, kWindow));
  }

  for (const char* broken :
       {"N3S3 1920 1080 fxaa", "N3S3 1920 1080 windowed\n", "N3S3 1920 1080",
        "N3S3 1920 1080 fxaa window\n", "N3S3 1920 1080 fxaa Windowed\n",
        "N3S3 1920 1080 fxaa windowed x\n", "N3S3 1920 1080 taa windowed\n",
        "N3S3 1920 1080 fxaawindowed\n", "N3S3 800 600 off windowed\n",
        "N3S2 1920 1080 fxaa windowed\n", "N3S1 1920 1080 windowed\n",
        "N3S4 1920 1080 fxaa windowed\n"}) {
    Put(record, broken);
    const auto read = disk.LoadStable();
    assert(read.status == JournalStatus::Corrupt && !read.resolution);
    assert(read.aa == AntiAliasing::Off && read.display_mode == kFull);
  }

  // 4K has no supersampled step, and rejected values leave the record alone.
  Put(record, "N3S3 3840 2160 ssaa windowed\n");
  assert(Holds(disk, k4k, AntiAliasing::Off, kWindow));
  assert(!disk.SaveStableVideo(k4k, AntiAliasing::Ssaa, kFull));
  assert(!disk.SaveStableVideo({800, 600}, AntiAliasing::Off, kFull));
  assert(!disk.SaveStableVideo(k1080p, static_cast<AntiAliasing>(3), kFull));
  assert(!disk.SaveStableVideo(k1080p, AntiAliasing::Off, static_cast<DisplayMode>(2)));
  assert(Get(record) == "N3S3 3840 2160 ssaa windowed\n");

  // The earlier writers keep the mode of an S3 record.
  assert(disk.SaveStableVideo(k1080p, AntiAliasing::Ssaa, kWindow));
  assert(disk.SaveStableVideo(k1440p, AntiAliasing::Fxaa));
  assert(Get(record) == "N3S3 2560 1440 fxaa windowed\n");
  assert(disk.SaveStable(k720p));
  assert(Get(record) == "N3S3 1280 720 fxaa windowed\n");
  assert(disk.SaveStableVideo(k720p, AntiAliasing::Ssaa));
  assert(disk.SaveStable(k4k));
  assert(Get(record) == "N3S3 3840 2160 off windowed\n");
  assert(disk.SaveStableVideo(k1080p, AntiAliasing::Off, kFull));
  assert(disk.SaveStable(k720p));
  assert(Get(record) == "N3S3 1280 720 off fullscreen\n");
  // Over a broken record they keep their own format.
  Put(record, "N3S3 1920 1080 fxaa");
  assert(disk.SaveStableVideo(k1080p, AntiAliasing::Off));
  assert(Get(record) == "N3S2 1920 1080 off\n");
  Put(record, "N3S3 1920 1080 fxaa");
  assert(disk.SaveStable(k720p));
  assert(Get(record) == "N3S1 1280 720\n");

  // A failed replacement leaves the whole previous record.
  assert(disk.SaveStableVideo(k1080p, AntiAliasing::Fxaa, kWindow));
  {
    BlockReplace blocked(record);
    assert(!disk.SaveStableVideo(k1440p, AntiAliasing::Ssaa, kFull));
    assert(!disk.SaveStableVideo(k1440p, AntiAliasing::Ssaa));
    assert(!disk.SaveStable(k1440p));
    assert(Holds(disk, k1080p, AntiAliasing::Fxaa, kWindow));
#ifndef _WIN32
    assert(blocked.refused() == 3);
#endif
  }
  assert(Get(record) == "N3S3 1920 1080 fxaa windowed\n");

  // The old trial's recovery and confirmation keep the mode.
  {
    RestartResolutionTrial trial(disk);
    assert(trial.Prepare(k1080p, k1440p));
    assert(trial.OnBoot(k1080p, 0).needs_confirmation);
  }
  {
    RestartResolutionTrial trial(disk);
    assert(trial.OnBoot(k1080p, 0).resolution == k1080p);
    assert(Holds(disk, k1080p, AntiAliasing::Fxaa, kWindow));
  }
  {
    RestartResolutionTrial trial(disk);
    assert(trial.Prepare(k1080p, k4k));
    assert(trial.OnBoot(k1080p, 0).needs_confirmation);
    assert(trial.BeginConfirmation(1));
    assert(trial.Confirm(2));
    assert(Holds(disk, k4k, AntiAliasing::Fxaa, kWindow));
    assert(disk.Load().status == JournalStatus::Empty);
  }

  if (DenyRead::Works()) {
    // A record that cannot be read might hold choices the old writers omit.
    {
      DenyRead denied(record);
      assert(!disk.SaveStableVideo(k1440p, AntiAliasing::Off));
      assert(!disk.SaveStable(k1440p));
    }
    assert(Get(record) == "N3S3 3840 2160 fxaa windowed\n");
  }
  fs::remove(record);
}

void TestCompleteVideoRecord(const fs::path& path) {
  const auto record = path / "resolution.stable";
  FileRestartJournal disk(path, {k720p, k1080p, k1440p, k4k});
  assert(!fs::exists(record));
  const auto empty = disk.LoadStable();
  assert(empty.status == JournalStatus::Empty && !empty.resolution);
  assert(empty.aa == AntiAliasing::Off && empty.display_mode == kFull);
  assert(empty.language == Language::English && empty.vsync && empty.anisotropic == Anisotropic::X4);
  assert(!fs::exists(record));

  struct Profile {
    const char* bytes;
    AntiAliasing aa;
    DisplayMode mode;
    Language language;
  };
  for (const auto& profile : {
           Profile{"N3S1 1920 1080\n", AntiAliasing::Off, kFull, Language::English},
           Profile{"N3S2 1920 1080 fxaa\n", AntiAliasing::Fxaa, kFull, Language::English},
           Profile{"N3S3 1920 1080 fxaa windowed\n", AntiAliasing::Fxaa, kWindow, Language::English},
           Profile{"N3S4 1920 1080 fxaa windowed es\n", AntiAliasing::Fxaa, kWindow, Language::Spanish},
       }) {
    Put(record, profile.bytes);
    assert(Get(record) == profile.bytes);
    const auto read = disk.LoadStable();
    assert(read.status == JournalStatus::Present && read.resolution == k1080p);
    assert(read.aa == profile.aa && read.display_mode == profile.mode);
    assert(read.language == profile.language && read.vsync && read.anisotropic == Anisotropic::X4);
    assert(Get(record) == profile.bytes);
  }

  struct Complete {
    const char* bytes;
    Language language;
    bool vsync;
    Anisotropic af;
  };
  for (const auto& profile : {
           Complete{"N3S5 1920 1080 fxaa windowed es on 4\n", Language::Spanish, true, Anisotropic::X4},
           Complete{"N3S5 1920 1080 fxaa windowed en off off\n", Language::English, false, Anisotropic::Off},
           Complete{"N3S5 1920 1080 fxaa windowed de on 2\n", Language::German, true, Anisotropic::X2},
           Complete{"N3S5 1920 1080 fxaa windowed fr off 8\n", Language::French, false, Anisotropic::X8},
           Complete{"N3S5 1920 1080 fxaa windowed it on 16\n", Language::Italian, true, Anisotropic::X16},
       }) {
    assert(disk.SaveStableVideo(k1080p, AntiAliasing::Fxaa, kWindow,
                                profile.language, profile.vsync, profile.af));
    assert(Get(record) == profile.bytes);
    const auto read = disk.LoadStable();
    assert(read.status == JournalStatus::Present && read.resolution == k1080p);
    assert(read.aa == AntiAliasing::Fxaa && read.display_mode == kWindow);
    assert(read.language == profile.language && read.vsync == profile.vsync &&
           read.anisotropic == profile.af);
    assert(Get(record) == profile.bytes);
  }

  for (const char* broken : {
           "N3S4 1920 1080 fxaa windowed\n", "N3S4 1920 1080 fxaa windowed ES\n",
           "N3S4 1920 1080 fxaa windowed pt\n", "N3S4 1920 1080 fxaa windowed es on\n",
           "N3S5 1920 1080 fxaa windowed\n", "N3S5 1920 1080 fxaa windowed es\n",
           "N3S5 1920 1080 fxaa windowed es on\n", "N3S5 1920 1080 fxaa windowed es on 4 x\n",
           "N3S5 1920 1080 fxaa windowed ES on 4\n", "N3S5 1920 1080 fxaa windowed pt on 4\n",
           "N3S5 1920 1080 fxaa windowed es On 4\n", "N3S5 1920 1080 fxaa windowed es true 4\n",
           "N3S5 1920 1080 fxaa windowed es on OFF\n", "N3S5 1920 1080 fxaa windowed es on 32\n",
           "N3S5 1920 1080 fxaa windowed es on 04\n", "N3S5 1920 1080 fxaa windowed es on 4x\n",
       }) {
    Put(record, broken);
    const auto read = disk.LoadStable();
    assert(read.status == JournalStatus::Corrupt && !read.resolution);
    assert(Get(record) == broken);
  }

  constexpr auto saved = "N3S5 1920 1080 ssaa windowed fr off 16\n";
  Put(record, saved);
  assert(disk.SaveStable(k4k));
  assert(Get(record) == "N3S5 3840 2160 off windowed fr off 16\n");

  Put(record, saved);
  assert(disk.SaveStableVideo(k1440p, AntiAliasing::Fxaa));
  assert(Get(record) == "N3S5 2560 1440 fxaa windowed fr off 16\n");

  Put(record, saved);
  assert(disk.SaveStableVideo(k720p, AntiAliasing::Off, kFull));
  assert(Get(record) == "N3S5 1280 720 off fullscreen fr off 16\n");

  Put(record, "N3S4 1920 1080 fxaa windowed it\n");
  assert(disk.SaveStableVideo(k720p, AntiAliasing::Off, kFull));
  assert(Get(record) == "N3S5 1280 720 off fullscreen it on 4\n");

  if (DenyRead::Works()) {
    Put(record, saved);
    {
      DenyRead denied(record);
      assert(disk.LoadStable().status == JournalStatus::IoError);
      assert(!disk.SaveStable(k1440p));
      assert(!disk.SaveStableVideo(k1440p, AntiAliasing::Off));
      assert(!disk.SaveStableVideo(k1440p, AntiAliasing::Off, kFull));
    }
    assert(Get(record) == saved);
  }

  Put(record, saved);
  constexpr auto invalid_aa = static_cast<AntiAliasing>(3);
  constexpr auto invalid_mode = static_cast<DisplayMode>(2);
  constexpr auto invalid_language = static_cast<Language>(5);
  constexpr auto invalid_af = static_cast<Anisotropic>(5);
  assert(!disk.SaveStableVideo(k1080p, invalid_aa, kFull, Language::Spanish, true, Anisotropic::X4));
  assert(!disk.SaveStableVideo(k1080p, AntiAliasing::Off, invalid_mode, Language::Spanish, true,
                               Anisotropic::X4));
  assert(!disk.SaveStableVideo(k1080p, AntiAliasing::Off, kFull, invalid_language, true, Anisotropic::X4));
  assert(!disk.SaveStableVideo(k1080p, AntiAliasing::Off, kFull, Language::Spanish, true, invalid_af));
  assert(!disk.SaveStableVideo(k4k, AntiAliasing::Ssaa, kFull, Language::Spanish, true, Anisotropic::X4));
  assert(!disk.SaveStableVideo({800, 600}, AntiAliasing::Off, kFull, Language::Spanish, true,
                               Anisotropic::X4));
  assert(Get(record) == saved);

  {
    BlockReplace blocked(record);
    assert(!disk.SaveStable(k4k));
    assert(!disk.SaveStableVideo(k720p, AntiAliasing::Off));
    assert(!disk.SaveStableVideo(k720p, AntiAliasing::Off, kFull));
    assert(!disk.SaveStableVideo(k720p, AntiAliasing::Off, kFull, Language::German, true, Anisotropic::X2));
#ifndef _WIN32
    assert(blocked.refused() == 4);
#endif
  }
  assert(Get(record) == saved);
}

void TestCompleteRecordResolutionTrial(const fs::path& path) {
  if (!DenyRead::Works()) return;
  const auto record = path / "resolution.stable";
  const auto pending = path / "resolution.pending";
  constexpr auto saved = "N3S5 1920 1080 ssaa windowed fr off 16\n";
  Put(record, saved);
  {
    ResolutionProfileLock lock;
    ResolutionProfileLock competitor;
    assert(lock.Acquire(path));
    assert(!competitor.Acquire(path));
    FileRestartJournal disk(path, {k1080p, k4k});
    RestartResolutionTrial trial(disk);
    assert(trial.Prepare(k1080p, k4k));
    assert(trial.OnBoot(k1080p, 0).needs_confirmation);
    assert(trial.BeginConfirmation(1));

    {
      DenyRead denied(record);
      assert(!trial.Confirm(2));
      assert(Get(pending) == "N3P1 1920 1080 3840 2160 2\n");
    }
    assert(Get(record) == saved);
  }
  {
    ResolutionProfileLock lock;
    assert(lock.Acquire(path));
    FileRestartJournal disk(path, {k1080p, k4k});
    RestartResolutionTrial trial(disk);
    const auto boot = trial.OnBoot(k1080p, 0);
    assert(boot.ok && !boot.needs_confirmation && boot.resolution == k4k);
    assert(Get(record) == "N3S5 3840 2160 off windowed fr off 16\n");
    assert(!fs::exists(pending));
  }
}

void TestDrawDistanceRecord(const fs::path& path) {
  using n3::settings::DrawDistance;
  const auto record = path / "resolution.stable";
  FileRestartJournal disk(path, {k720p, k1080p});
  Put(record, "N3S5 1920 1080 off fullscreen es on 4\n");
  assert(disk.LoadStable().draw_distance == DrawDistance::X1);
  for (const auto& [value, name] : {std::pair{DrawDistance::X1_5, "1.5"}, {DrawDistance::X2, "2"}}) {
    assert(disk.SaveStableVideo(k1080p, AntiAliasing::Off, kFull, Language::Spanish, true,
                                Anisotropic::X4, value));
    assert(Get(record) == std::string("N3S6 1920 1080 off fullscreen es on 4 ") + name + " 100\n");
    assert(disk.LoadStable().draw_distance == value);
  }
  // Older writers keep it.
  assert(disk.SaveStable(k720p));
  assert(Get(record) == "N3S6 1280 720 off fullscreen es on 4 2 100\n");
  // The default stays in the format earlier builds read.
  assert(disk.SaveStableVideo(k1080p, AntiAliasing::Off, kFull, Language::Spanish, true,
                              Anisotropic::X4, DrawDistance::X1));
  assert(Get(record) == "N3S5 1920 1080 off fullscreen es on 4\n");
  assert(!disk.SaveStableVideo(k1080p, AntiAliasing::Off, kFull, Language::Spanish, true,
                               Anisotropic::X4, static_cast<DrawDistance>(3)));
  using n3::settings::MinimapSize;
  for (const auto& [value, name] : {std::pair{MinimapSize::X125, "125"}, {MinimapSize::X150, "150"}}) {
    assert(disk.SaveStableVideo(k1080p, AntiAliasing::Off, kFull, Language::Spanish, true,
                                Anisotropic::X4, DrawDistance::X1, value));
    assert(Get(record) == std::string("N3S6 1920 1080 off fullscreen es on 4 1 ") + name + "\n");
    assert(disk.LoadStable().minimap_size == value);
  }
  assert(disk.SaveStable(k720p));
  assert(Get(record) == "N3S6 1280 720 off fullscreen es on 4 1 150\n");
  assert(!disk.SaveStableVideo(k1080p, AntiAliasing::Off, kFull, Language::Spanish, true,
                               Anisotropic::X4, DrawDistance::X1, static_cast<MinimapSize>(3)));
  for (const auto* bad : {"N3S6 1920 1080 off fullscreen es on 4 2\n",
                          "N3S6 1920 1080 off fullscreen es on 4 2 110\n",
                          "N3S6 1920 1080 off fullscreen es on 4\n",
                          "N3S6 1920 1080 off fullscreen es on 4 3\n",
                          "N3S6 1920 1080 off fullscreen es on 4 1.5x\n"}) {
    Put(record, bad);
    assert(disk.LoadStable().status == JournalStatus::Corrupt);
  }
  fs::remove(record);
}

}  // namespace

int main() {
  const auto path = fs::temp_directory_path() /
      ("n3-journal-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  assert(fs::create_directory(path));
  const Resolution old{1280, 720};
  const Resolution candidate{1920, 1080};
  const Resolution four_k{3840, 2160};
  {
    FileRestartJournal disk(path, {old, candidate, four_k});
    assert(disk.Load().status == JournalStatus::Empty);
    assert(disk.LoadStable().status == JournalStatus::Empty);
    assert(disk.SaveStable(old));
    assert(disk.LoadStable().resolution == old);
    RestartResolutionTrial first(disk);
    assert(first.Prepare(old, candidate));
    assert(first.OnBoot(old, 0).needs_confirmation);
  }
  {
    // A fresh backend/process must recover the last confirmed resolution.
    FileRestartJournal disk(path, {old, candidate, four_k});
    RestartResolutionTrial restarted(disk);
    const auto recovered = restarted.OnBoot(old, 0);
    assert(recovered.ok && recovered.resolution == old);
    assert(disk.Load().status == JournalStatus::Empty);
    assert(disk.LoadStable().resolution == old);
    assert(restarted.Prepare(old, four_k));
  }
  {
    FileRestartJournal disk(path, {old, candidate, four_k});
    RestartResolutionTrial restarted(disk);
    const auto boot = restarted.OnBoot(old, 100);
    assert(boot.ok && boot.needs_confirmation && boot.resolution == four_k);
    assert(restarted.BeginConfirmation(5000));
    assert(restarted.Confirm(10000));
    assert(disk.LoadStable().resolution == four_k);
    assert(disk.Load().status == JournalStatus::Empty);
  }
  {
    // Invalid or truncated journals must never select the candidate mode.
    std::ofstream out(path / "resolution.pending", std::ios::binary);
    out << "N3P1 1280 720 1920";
    out.close();
    FileRestartJournal disk(path, {old, candidate});
    assert(disk.Load().status == JournalStatus::Corrupt);
    RestartResolutionTrial restarted(disk);
    const auto boot = restarted.OnBoot(old, 0);
    assert(!boot.ok && boot.resolution == old);
  }
  {
    fs::remove(path / "resolution.pending");
    FileRestartJournal disk(path, {old, candidate, four_k});
    assert(disk.SaveStable(old));
    assert(disk.Write({old, candidate, PendingPhase::Confirmed}));
    RestartResolutionTrial restarted(disk);
    const auto boot = restarted.OnBoot(old, 0);
    assert(boot.ok && boot.resolution == candidate);
    assert(disk.LoadStable().resolution == candidate);
    assert(disk.Load().status == JournalStatus::Empty);
  }
#if !defined(_WIN32)
  {
    fs::remove(path / "resolution.pending");
    const auto outside = path / "protected";
    { std::ofstream out(outside); out << "untouched"; }
    fs::create_symlink(outside, path / "resolution.pending");
    FileRestartJournal disk(path, {old, candidate});
    assert(disk.Load().status == JournalStatus::Corrupt);
    assert(disk.Write({old, candidate, PendingPhase::Prepared}));
    std::ifstream in(outside);
    std::string text;
    in >> text;
    assert(text == "untouched");
  }
  {
    fs::remove(path / "resolution.pending");
    assert(::mkfifo((path / "resolution.pending").c_str(), 0600) == 0);
    FileRestartJournal disk(path, {old, candidate});
    assert(disk.Load().status == JournalStatus::Corrupt);
  }
#endif
  fs::remove(path / "resolution.pending");
  fs::remove(path / "resolution.stable");
  TestVideoRecord(path);
  TestUnreadableRecord(path);
  TestDisplayModeRecord(path);
  TestCompleteVideoRecord(path);
  TestCompleteRecordResolutionTrial(path);
  TestDrawDistanceRecord(path);
  fs::remove_all(path);
}

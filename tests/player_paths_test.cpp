// Where the player's program reads and writes, and what it refuses before it
// writes anything. Only the standard library, on a temporary tree.
#include "recomp/player_paths.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using n3::recomp::CheckPlayerWritePaths;
using n3::recomp::PlayerPathChoices;
using n3::recomp::PlayerPaths;
using n3::recomp::ResolvePlayerPaths;

namespace {

int failures = 0;

void Check(bool ok, const char* what) {
  if (ok) return;
  std::fprintf(stderr, "FAILED: %s\n", what);
  ++failures;
}

void Same(const fs::path& actual, const fs::path& expected, const char* what) {
  if (actual == expected) return;
  std::fprintf(stderr, "FAILED: %s: %s, expected %s\n", what, actual.string().c_str(),
               expected.string().c_str());
  ++failures;
}

void Touch(const fs::path& file) {
  fs::create_directories(file.parent_path());
  std::ofstream(file, std::ios::binary) << "abc";
}

bool Contains(const std::optional<std::string>& text, const std::string& part) {
  return text && text->find(part) != std::string::npos;
}

}  // namespace

int main() {
  std::error_code code;
  const auto root =
      fs::weakly_canonical(fs::temp_directory_path(code), code) /
      ("n3-player-paths-" + std::to_string(std::rand()) + "-" +
       std::to_string(static_cast<unsigned long long>(
           fs::file_time_type::clock::now().time_since_epoch().count())));
  fs::remove_all(root, code);
  const auto program = root / "home";
  fs::create_directories(program);

  // Without arguments everything is beside the program.
  {
    const auto paths = ResolvePlayerPaths(program, {}, {});
    Same(paths.data, program / "recompdata", "data");
    Same(paths.game, program / "recompdata" / "game", "game");
    Same(paths.app, program / "recompdata", "app root");
    Same(paths.user, program / "recompdata", "user root");
    Same(paths.cache, program / "recompdata" / "cache" / "rexglue-0.15.0", "cache root");
    Same(paths.logs, program / "recompdata" / "logs", "log root");
  }
  // The launcher moves all of it; a relative value counts from the program.
  {
    const auto moved = root / "launcher data";
    Same(ResolvePlayerPaths(program, moved, {}).data, moved, "absolute launcher folder");
    Same(ResolvePlayerPaths(program, moved, {}).game, moved / "game", "game under the launcher");
    Same(ResolvePlayerPaths(program, "datos/otros", {}).data, program / "datos" / "otros",
         "relative launcher folder");
  }
  // The cache follows the profile; the logs follow the app folder.
  {
    PlayerPathChoices chosen;
    chosen.user = root / "profile";
    const auto paths = ResolvePlayerPaths(program, {}, chosen);
    Same(paths.user, root / "profile", "chosen profile");
    Same(paths.cache, root / "profile" / "cache" / "rexglue-0.15.0", "cache follows the profile");
    Same(paths.logs, program / "recompdata" / "logs", "logs stay with the data");
    chosen.app = root / "app";
    Same(ResolvePlayerPaths(program, {}, chosen).logs, root / "app" / "logs", "logs follow app");
    chosen.cache = root / "cache";
    chosen.logs = root / "my logs";
    chosen.game = root / "my game";
    const auto all = ResolvePlayerPaths(program, {}, chosen);
    Same(all.cache, root / "cache", "chosen cache");
    Same(all.logs, root / "my logs", "chosen logs");
    Same(all.game, root / "my game", "chosen game");
  }
  // A relative choice counts from where the program was run, as the SDK reads it.
  {
    PlayerPathChoices chosen;
    chosen.cache = "other-cache";
    Same(ResolvePlayerPaths(program, {}, chosen).cache, fs::current_path() / "other-cache",
         "relative choice");
  }

  const auto data = program / "recompdata";
  const auto game = data / "game";
  Touch(game / "default.xex");
  Check(!CheckPlayerWritePaths(ResolvePlayerPaths(program, {}, {}), {}),
        "a plain data folder is accepted");
  Check(!fs::exists(data / "logs") && !fs::exists(data / "cache"), "checking writes nothing");

  // Nothing the program writes may be inside the game data.
  Check(Contains(CheckPlayerWritePaths(ResolvePlayerPaths(program, game, {}), {}),
                 "inside the game data"),
        "data folder inside the game");
  for (int which = 0; which < 4; ++which) {
    PlayerPathChoices chosen;
    (which == 0 ? chosen.app : which == 1 ? chosen.user : which == 2 ? chosen.cache : chosen.logs) =
        game / "inside";
    Check(Contains(CheckPlayerWritePaths(ResolvePlayerPaths(program, {}, chosen), {}),
                   "inside the game data"),
          "a chosen folder inside the game");
  }
  {
    const auto paths = ResolvePlayerPaths(program, {}, {});
    Check(Contains(CheckPlayerWritePaths(paths, game / "default.xex"), "inside the game data"),
          "a log file inside the game");
    Check(!CheckPlayerWritePaths(paths, "named.log"), "a log name counts from the log folder");
    // The SDK appends to an absolute path as it is, and a relative one with
    // folders in it leaves the log folder: only a file name is taken.
    for (const auto& elsewhere :
         {root / "other.log", data / "resolution.stable", paths.logs / "inside.log",
          fs::path("../resolution.stable"), fs::path("sub/named.log"), fs::path(".."),
          fs::path(".")}) {
      Check(Contains(CheckPlayerWritePaths(paths, elsewhere), "will not write its log"),
            "a log that is not a file name");
    }
  }

  // A link in a folder the SDK writes under may not lead into the game data.
  fs::create_directory_symlink(game, data / "4D5307DB", code);
  if (!code) {
    Check(Contains(CheckPlayerWritePaths(ResolvePlayerPaths(program, {}, {}), {}),
                   "leads inside the game data"),
          "a title folder linked into the game");
    fs::remove(data / "4D5307DB", code);
    // The link the build makes to the game is read, not written.
    const auto prepared = root / "prepared";
    Touch(prepared / "default.xex");
    fs::remove_all(game, code);
    fs::create_directory_symlink(prepared, game, code);
    Check(!CheckPlayerWritePaths(ResolvePlayerPaths(program, {}, {}), {}),
          "the game link is allowed");
    PlayerPathChoices chosen;
    chosen.game = prepared;
    Check(!CheckPlayerWritePaths(ResolvePlayerPaths(program, {}, chosen), {}),
          "and also when the game is chosen elsewhere");
  }

  fs::remove_all(root, code);
  if (failures) return 1;
  std::puts("player paths: all checks passed");
  return 0;
}

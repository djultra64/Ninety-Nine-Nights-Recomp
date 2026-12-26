#include "recomp/player_paths.h"

#include "recomp/xenos_write_guard.h"

#include <chrono>
#include <fstream>
#include <system_error>
#include <vector>

namespace n3::recomp {
namespace {

std::filesystem::path Absolute(const std::filesystem::path& path) {
  std::error_code code;
  auto absolute = std::filesystem::absolute(path, code);
  return code ? path : absolute;
}

std::string Utf8(const std::filesystem::path& path) {
  const auto text = path.u8string();
  return std::string(text.begin(), text.end());
}

bool WriteByte(const std::filesystem::path& file) {
  std::ofstream stream(file, std::ios::binary);
  stream.put('n').flush();
  return stream.good();
}

// Creates a file, then another that replaces it, as the journal and the saves
// are written. Neither stays.
bool CanReplaceFiles(const std::filesystem::path& folder) {
  std::error_code code;
  std::filesystem::create_directories(folder, code);
  // Two profiles may share the log folder, each under its own lock.
  const auto name = ".n3-write-check-" + std::to_string(static_cast<unsigned long long>(
                        std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto file = folder / name;
  const auto next = folder / (name + ".new");
  bool replaced = false;
  if (WriteByte(file) && WriteByte(next)) {
    std::filesystem::rename(next, file, code);
    replaced = !code;
  }
  std::filesystem::remove(next, code);
  std::filesystem::remove(file, code);
  return replaced;
}

}  // namespace

PlayerPaths ResolvePlayerPaths(const std::filesystem::path& program_folder,
                               const std::filesystem::path& launcher_data,
                               const PlayerPathChoices& chosen) {
  const auto pick = [](const std::filesystem::path& choice, const std::filesystem::path& otherwise) {
    return choice.empty() ? otherwise : Absolute(choice);
  };
  PlayerPaths paths;
  paths.data = Absolute(program_folder /
                        (launcher_data.empty() ? std::filesystem::path("recompdata")
                                               : launcher_data));
  paths.game = pick(chosen.game, paths.data / "game");
  paths.app = pick(chosen.app, paths.data);
  paths.user = pick(chosen.user, paths.data);
  paths.cache = pick(chosen.cache, paths.user / "cache" / "rexglue-0.15.0");
  paths.logs = pick(chosen.logs, paths.app / "logs");
  return paths;
}

std::optional<std::string> CheckPlayerWritePaths(const PlayerPaths& paths,
                                                 const std::filesystem::path& log_file) {
  std::vector<std::filesystem::path> targets{paths.app, paths.user, paths.cache, paths.logs};
  // An absolute name replaces the folder.
  if (!log_file.empty()) targets.push_back(paths.logs / log_file);
  for (const auto& target : targets) {
    const auto game = GameDataAround(target);
    if (game.empty()) continue;
    return "N3 will not write in " + Utf8(target) + ": it is inside the game data in " +
           Utf8(game) + ". Choose a folder outside it.";
  }
  // The SDK appends to an absolute name as it is, which may be a save or the
  // journal, and a name with folders in it leaves the log folder.
  if (!log_file.empty() &&
      (log_file.filename() != log_file || log_file == "." || log_file == "..")) {
    return "N3 will not write its log in " + Utf8(log_file) +
           ": --log_file takes only a file name, which goes in " + Utf8(paths.logs) + ".";
  }
  // The SDK writes the title's folder, the profile's and the user's under the
  // user root, and creates them when they are missing: a link in any of them
  // would carry the write into the game data. The game's own link, which the
  // program only reads, is the one allowed, also when another game is chosen.
  const std::vector<std::filesystem::path> read_links{paths.game, paths.data / "game"};
  for (const auto* root : {&paths.user, &paths.app, &paths.cache, &paths.logs}) {
    // A folder inside the user root was walked with it.
    if (root != &paths.user && (*root == paths.user || IsInside(*root, paths.user))) continue;
    const auto found = FindLinkIntoGameData(*root, read_links);
    if (!found) continue;
    return "N3 will not write in " + Utf8(*root) + ": " + Utf8(found->link) +
           " leads inside the game data in " + Utf8(found->game) +
           ". Remove that link or choose another data folder.";
  }
  return std::nullopt;
}

std::optional<std::string> CheckPlayerFoldersWritable(const PlayerPaths& paths) {
  for (const auto* folder : {&paths.user, &paths.logs}) {
    if (CanReplaceFiles(*folder)) continue;
    return "N3 cannot write in " + Utf8(*folder) +
           ", so nothing would be saved. Check the folder's permissions and that the disk has room.";
  }
  return std::nullopt;
}

}  // namespace n3::recomp

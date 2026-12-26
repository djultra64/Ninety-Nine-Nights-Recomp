#pragma once

// Where the player's program reads and writes. It takes the game and keeps
// everything it writes in a folder beside itself, unless the launcher or the
// command line names another. Only the standard library.

#include <filesystem>
#include <optional>
#include <string>

namespace n3::recomp {

// The folders the command line chose; empty where it chose none.
struct PlayerPathChoices {
  std::filesystem::path game, app, user, cache, logs;
};

struct PlayerPaths {
  std::filesystem::path data;   // recompdata, or RECOMPLAUNCHER_DATA
  std::filesystem::path game;   // title.game_root
  std::filesystem::path app;    // app.root
  std::filesystem::path user;   // app.user_root: saves and the video record
  std::filesystem::path cache;  // app.cache_root, apart from other SDK versions'
  std::filesystem::path logs;   // app.log_root
};

// All absolute. A relative `launcher_data` counts from `program_folder`, a
// relative choice from the working folder.
PlayerPaths ResolvePlayerPaths(const std::filesystem::path& program_folder,
                               const std::filesystem::path& launcher_data,
                               const PlayerPathChoices& chosen);

// What to tell the player when the program would write into the game data, or
// nothing. `log_file` is the chosen log file name, if any. Creates nothing.
std::optional<std::string> CheckPlayerWritePaths(const PlayerPaths& paths,
                                                 const std::filesystem::path& log_file);

// Why nothing could be saved, if the profile or the log folder cannot create and
// replace a file. It creates both folders and writes in them, so it is for after
// CheckPlayerWritePaths and under the profile's lock.
std::optional<std::string> CheckPlayerFoldersWritable(const PlayerPaths& paths);

}  // namespace n3::recomp

// The writes guard: no folder the program writes in may lead into the game data.
// Links and junctions are made in a temporary tree; without the right to make
// either, the test is skipped (CTest code 77).
#include "recomp/xenos_write_guard.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace fs = std::filesystem;
using n3::recomp::FindLinkIntoGameData;
using n3::recomp::GameDataAround;

namespace {

int failures = 0;

void Check(bool ok, const char* what) {
  if (ok) return;
  std::fprintf(stderr, "FAILED: %s\n", what);
  ++failures;
}

void Touch(const fs::path& file) {
  fs::create_directories(file.parent_path());
  std::ofstream(file, std::ios::binary) << "abc";
}

// A link to a folder: a symbolic link, or else a junction on Windows, which
// needs no special right.
bool LinkFolder(const fs::path& target, const fs::path& link) {
  std::error_code code;
  fs::create_directory_symlink(target, link, code);
  if (!code) return true;
#ifdef _WIN32
  const auto command = L"mklink /J \"" + link.wstring() + L"\" \"" + target.wstring() + L"\" >nul";
  if (_wsystem((L"cmd /c \"" + command + L"\"").c_str()) == 0) return fs::exists(link);
#endif
  return false;
}

bool LinkFile(const fs::path& target, const fs::path& link) {
  std::error_code code;
  fs::create_symlink(target, link, code);
  return !code;
}

}  // namespace

int main() {
  std::error_code code;
  const auto root =
      fs::weakly_canonical(fs::temp_directory_path(code), code) /
      ("n3-write-guard-" + std::to_string(std::rand()) + "-" +
       std::to_string(static_cast<unsigned long long>(
           fs::file_time_type::clock::now().time_since_epoch().count())));
  fs::remove_all(root, code);
  const auto game = root / "prepared";
  const auto data = root / "home" / "recompdata";
  const auto elsewhere = root / "elsewhere";
  Touch(game / "default.xex");
  Touch(game / "media" / "a.bin");
  fs::create_directories(data);
  fs::create_directories(elsewhere);

  // The intended read link, as the build makes it.
  if (!LinkFolder(game, data / "game")) {
    std::puts("skipped: cannot make links or junctions here");
    fs::remove_all(root, code);
    return 77;
  }
  const auto read_link = data / "game";

  // A tree with only real folders, and the intended link, is fine.
  fs::create_directories(data / "4D5307DB" / "profile" / "Player");
  Touch(data / "4D5307DB" / "profile" / "Player" / "00000001");
  fs::create_directories(data / "cache");
  Check(!FindLinkIntoGameData(data, {read_link}), "real folders and the read link pass");
  // Whatever the SDK finds beside it is not the guard's concern.
  Check(GameDataAround(data).empty(), "the data folder itself is outside the game data");

  Check(n3::recomp::IsInside(data / "cache", data), "the cache folder is inside the data folder");
  Check(!n3::recomp::IsInside(data, data), "a folder is not inside itself");
  Check(!n3::recomp::IsInside(elsewhere, data), "another folder is not inside the data folder");

  // A link elsewhere is not game data.
  const auto outside = data / "4D5307DB" / "profile" / "Other";
  if (LinkFolder(elsewhere, outside)) {
    Check(!FindLinkIntoGameData(data, {read_link}), "a link to another folder passes");
    fs::remove(outside, code);
  }

  // The title folder is a link to the game data: the SDK would create the
  // profile and write the setting under it.
  fs::remove_all(data / "4D5307DB", code);
  Check(LinkFolder(game, data / "4D5307DB"), "make the title link");
  auto found = FindLinkIntoGameData(data, {read_link});
  Check(found.has_value(), "the title folder linked to the game data is found");
  if (found) {
    Check(fs::equivalent(found->game, game, code), "the game data it leads into is reported");
    Check(found->link.filename() == "4D5307DB", "the link itself is reported");
  }
  fs::remove(data / "4D5307DB", code);

  // Deeper: the profile folder, and the user's folder, each led into a
  // subfolder of the game data.
  fs::create_directories(data / "4D5307DB");
  Check(LinkFolder(game / "media", data / "4D5307DB" / "profile"), "make the profile link");
  Check(FindLinkIntoGameData(data, {read_link}).has_value(), "a profile folder linked inside is found");
  fs::remove(data / "4D5307DB" / "profile", code);
  fs::create_directories(data / "4D5307DB" / "profile");
  Check(LinkFolder(game, data / "4D5307DB" / "profile" / "Player"), "make the user link");
  Check(FindLinkIntoGameData(data, {read_link}).has_value(), "a user folder linked inside is found");
  fs::remove(data / "4D5307DB" / "profile" / "Player", code);

  // A setting file that is a link to a game file.
  fs::create_directories(data / "4D5307DB" / "profile" / "Player");
  if (LinkFile(game / "default.xex", data / "4D5307DB" / "profile" / "Player" / "00000002")) {
    Check(FindLinkIntoGameData(data, {read_link}).has_value(), "a file linked to the game is found");
  }
  fs::remove_all(data / "4D5307DB", code);

  // Another link to the game data is not the intended one, even though it
  // leads to the same place; only the read link beside the data is spared.
  Check(LinkFolder(game, data / "otra"), "make a second link");
  Check(FindLinkIntoGameData(data, {read_link}).has_value(), "a second link to the same data is found");
  fs::remove(data / "otra", code);

  // The cache folder is a place the program writes, whether or not it is
  // inside the data folder.
  Check(LinkFolder(game, data / "cache" / "shaders"), "make the cache link");
  Check(FindLinkIntoGameData(data / "cache", {read_link}).has_value(),
        "a link inside the cache folder is found");
  fs::remove(data / "cache" / "shaders", code);

  // The folder where the read link is not the player's, nothing to skip.
  Check(FindLinkIntoGameData(data, {elsewhere / "game"}).has_value(),
        "the read link is found when it is not the folder given as allowed");

  // Never followed: a link must not lead the walk into the game data's files.
  Check(!FindLinkIntoGameData(root / "nonexistent", {read_link}), "a folder that does not exist passes");

  fs::remove(read_link, code);
  fs::remove_all(root, code);
  if (failures) return 1;
  std::puts("write guard: all checks passed");
  return 0;
}

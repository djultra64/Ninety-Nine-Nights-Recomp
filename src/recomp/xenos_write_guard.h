#pragma once

// What the player's program checks before it writes anything: no folder it
// writes in may lead into the game data. Only the standard library, so that a
// test can run it on a temporary tree.

#include <cstddef>
#include <cwctype>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace n3::recomp {

// The folder with the game that writing `target` would reach into, or empty.
inline std::filesystem::path GameDataAround(const std::filesystem::path& target) {
  std::error_code code;
  auto folder = std::filesystem::absolute(target, code);
  // Resolved: a link or junction may lead into the game data.
  if (const auto resolved = std::filesystem::weakly_canonical(folder, code); !code)
    folder = resolved;
  while (!std::filesystem::is_regular_file(folder / "default.xex", code)) {
    auto parent = folder.parent_path();
    if (parent == folder) return {};
    folder = std::move(parent);
  }
  return folder;
}

// Whether `path` is below `folder`, as the paths are written.
inline bool IsInside(const std::filesystem::path& path, const std::filesystem::path& folder) {
  std::error_code code;
  const auto relative = std::filesystem::absolute(path, code).lexically_normal().lexically_relative(
      std::filesystem::absolute(folder, code).lexically_normal());
  return !code && !relative.empty() && *relative.begin() != "." && *relative.begin() != "..";
}

struct WriteLink {
  std::filesystem::path link;  // The link, junction or reparse point found.
  std::filesystem::path game;  // The game data it leads into.
};

namespace write_guard {

inline bool IsLink(const std::filesystem::path& path) {
  std::error_code code;
  const auto type = std::filesystem::symlink_status(path, code).type();
  if (code) return false;
  if (type == std::filesystem::file_type::symlink) return true;
#ifdef _WIN32
  return type == std::filesystem::file_type::junction;
#else
  return false;
#endif
}

inline bool SameName(const std::filesystem::path& a, const std::filesystem::path& b) {
  const auto left = a.native();
  const auto right = b.native();
  if (left.size() != right.size()) return false;
  for (std::size_t i = 0; i < left.size(); ++i) {
#ifdef _WIN32
    // Windows names do not differ by case.
    if (std::towlower(left[i]) != std::towlower(right[i])) return false;
#else
    if (left[i] != right[i]) return false;
#endif
  }
  return true;
}

// The one place the program reads the game from. Its own parent is resolved,
// so a different link to the same data does not count as it.
inline bool IsReadLink(const std::filesystem::path& path, const std::filesystem::path& allowed) {
  if (allowed.empty()) return false;
  std::error_code code;
  const auto folder = std::filesystem::absolute(path.parent_path(), code);
  const auto other = std::filesystem::absolute(allowed.parent_path(), code);
  return !code && SameName(path.filename(), allowed.filename()) &&
         std::filesystem::equivalent(folder, other, code) && !code;
}

inline bool IsAnyReadLink(const std::filesystem::path& path,
                          const std::vector<std::filesystem::path>& allowed) {
  for (const auto& one : allowed) {
    if (IsReadLink(path, one)) return true;
  }
  return false;
}

// Where the link leads, also when what it points to does not exist yet and a
// write would create it.
inline std::filesystem::path Destination(const std::filesystem::path& link) {
  std::error_code code;
  if (std::filesystem::exists(link, code)) return link;
  const auto target = std::filesystem::read_symlink(link, code);
  if (code || target.empty()) return link;
  return target.is_absolute() ? target : link.parent_path() / target;
}

inline std::optional<WriteLink> Walk(const std::filesystem::path& folder,
                                     const std::vector<std::filesystem::path>& read_links,
                                     int depth) {
  std::error_code code;
  for (std::filesystem::directory_iterator it(
           folder, std::filesystem::directory_options::skip_permission_denied, code),
       end;
       !code && it != end; it.increment(code)) {
    const auto path = it->path();
    if (IsAnyReadLink(path, read_links)) continue;
    if (IsLink(path)) {
      // Not followed: where it leads is what counts.
      if (const auto game = GameDataAround(Destination(path)); !game.empty()) {
        return WriteLink{path, game};
      }
      continue;
    }
    std::error_code kind;
    if (depth > 0 && std::filesystem::is_directory(path, kind)) {
      if (auto found = Walk(path, read_links, depth - 1)) return found;
    }
  }
  return std::nullopt;
}

}  // namespace write_guard

// The first link, junction or symbolic link found anywhere under `root` that
// leads into game data, or nothing. The SDK writes under its user data root a
// title folder, a profile folder and the user's folder, and creates them
// when they are missing, so a link in any of them lets a write land in the
// game data. `read_links` are the links made on purpose to the game the program
// reads, which are not followed and not reported.
inline std::optional<WriteLink> FindLinkIntoGameData(
    const std::filesystem::path& root, const std::vector<std::filesystem::path>& read_links) {
  // The SDK's own folders are a few levels deep; this reaches past saves.
  return write_guard::Walk(root, read_links, 8);
}

}  // namespace n3::recomp

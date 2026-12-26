#include <cstdio>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "recomp/xex_guard.h"

#define CHECK(condition) \
  do { if (!(condition)) { \
    std::fprintf(stderr, "FAILED: %s at line %d\n", #condition, __LINE__); \
    return 1; \
  } } while (false)

int main() {
  const auto directory = std::filesystem::temp_directory_path() /
      ("n3-xex-guard-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  CHECK(std::filesystem::create_directory(directory));
  const auto file = directory / "default.xex";
  const std::string expected = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
  { std::ofstream out(file, std::ios::binary); out << "abc"; }
  std::string reason;
  CHECK(n3::VerifyFileSha256(file, expected, reason));
#ifndef _WIN32
  const auto link = directory / "linked.xex";
  std::filesystem::create_symlink(file, link);
  CHECK(!n3::VerifyFileSha256(link, expected, reason));
  const auto fifo = directory / "pipe.xex";
  CHECK(::mkfifo(fifo.c_str(), 0600) == 0);
  CHECK(!n3::VerifyFileSha256(fifo, expected, reason));
#endif
  { std::ofstream out(file, std::ios::binary | std::ios::trunc); out << "abd"; }
  CHECK(!n3::VerifyFileSha256(file, expected, reason));
  CHECK(!reason.empty());
  std::filesystem::remove(file);
  CHECK(!n3::VerifyFileSha256(file, expected, reason));
  CHECK(!n3::VerifyFileSha256(directory, expected, reason));

  // The host's guard: <root>/default.xex, and nothing that stands in for it or patches it.
  const auto write = [](const std::filesystem::path& path, const char* text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
  };
  const auto verify = [&](const char* entry, const std::filesystem::path& overlay) {
    reason.clear();
    return n3::VerifyGameExecutable(directory, entry, overlay, expected, reason);
  };
  const auto refused_for = [&](const char* word) { return reason.find(word) != std::string::npos; };
  write(file, "abc");
  write(directory / "other.bin", "unrelated");
  CHECK(verify("default.xex", {}));

  write(directory / "other.xex", "another executable");
  CHECK(!verify("other.xex", {}));
  CHECK(refused_for("title.entry"));
  CHECK(!verify("", {}));
  CHECK(refused_for("title.entry"));

  const auto overlay = directory / "overlay";
  CHECK(std::filesystem::create_directory(overlay));
  write(overlay / "default.xex", "another executable");
  CHECK(!verify("default.xex", overlay));
  CHECK(refused_for("title.game_vfs_overlay"));

  for (const char* patch : {"default.xexp", "DEFAULT.XexP"}) {
    write(directory / patch, "patch");
    CHECK(!verify("default.xex", {}));
    CHECK(refused_for("patch"));
    std::filesystem::remove(directory / patch);
  }
#ifndef _WIN32
  // The game mount ignores case, so a second spelling could be the one that loads.
  write(directory / "Default.XEX", "another executable");
  CHECK(!verify("default.xex", {}));
  std::filesystem::remove(directory / "Default.XEX");
#endif
  write(file, "abd");
  CHECK(!verify("default.xex", {}));
  CHECK(refused_for("SHA-256"));
#ifndef _WIN32
  // On Linux the player's game folder links to the files it did not change. The
  // SDK follows the link, so what it leads to is what gets checked.
  const auto original = directory / "original";
  CHECK(std::filesystem::create_directory(original));
  write(original / "default.xex", "abc");
  std::filesystem::remove(file);
  std::filesystem::create_symlink(original / "default.xex", file);
  CHECK(verify("default.xex", {}));
  write(original / "default.xex", "abd");
  CHECK(!verify("default.xex", {}));
  CHECK(refused_for("SHA-256"));
  std::filesystem::remove(original / "default.xex");
  CHECK(!verify("default.xex", {}));
  CHECK(refused_for("cannot be opened"));
#endif
  std::filesystem::remove_all(directory);
}

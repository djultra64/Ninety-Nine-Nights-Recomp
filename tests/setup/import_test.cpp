#include "setup/import.h"

#include <cassert>
#include <chrono>
#include <fstream>
#include <sstream>
#include <vector>

using namespace n3::setup;
namespace fs = std::filesystem;
namespace {
const Edition kTest{
    "a0b99a18a8924e9ac1cfa5e1da91ca1e1a1f8490ed6bca8dc76bbc537cc734b5",
    "2c9c7f6a8b224717a39035072f4129e710139de77bfd6ec6622aa8b0db7b2fd1",
    "a0b99a18a8924e9ac1cfa5e1da91ca1e1a1f8490ed6bca8dc76bbc537cc734b5",
    {{"default.xex", "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08"}}};
void Put(const fs::path& file, const char* value) {
  fs::create_directories(file.parent_path());
  std::ofstream(file, std::ios::binary) << value;
}
std::string Read(const fs::path& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}
template <class Exception = std::exception, class F>
void Refuse(F f) {
  try {
    f();
  } catch (const Exception&) {
    return;
  }
  assert(false && "Expected a refusal");
}
}  // namespace

int main() {
  const auto root = fs::temp_directory_path() /
      ("n3-import-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  assert(fs::create_directory(root));
  const auto disc = root / u8"Disc 例";
  const auto dest = root / u8"Portable É";
  const auto file = disc / "data/Game.txt";
  const auto ready = dest / "game/.n3-ready";
  Put(file, "ab");
  Put(disc / "default.xex", "test");
  Put(disc / "$SystemUpdate/not-needed", "update");
  Put(dest / "user/progress", "save");
  Refuse<WrongInput>([&] { Prepare(dest, {}, {}, kTest); });
  Refuse([&] { Prepare(disc / "output", disc, {}, kTest); });
  assert(!fs::exists(disc / "output"));
  Put(disc / "DEFAULT.XEXP", "patch");
  Refuse<WrongInput>([&] { Prepare(dest, disc, {}, kTest); });
  fs::remove(disc / "DEFAULT.XEXP");
  Put(file, "a");
  Refuse<WrongInput>([&] { Prepare(dest, disc, {}, kTest); });
  Put(file, "xx");
  Refuse<WrongInput>([&] { Prepare(dest, disc, {}, kTest); });
  assert(!fs::exists(ready));
  Put(file, "ab");
  bool cancelled = false;
  Refuse([&] {
    Prepare(dest, disc, [&](double fraction, std::string_view) {
      if (fraction > 0.1 && fraction < 1) {
        cancelled = true;
        throw std::runtime_error("Cancelled");
      }
    }, kTest);
  });
  assert(cancelled && !fs::exists(ready));
  std::vector<double> updates;
  Prepare(dest, disc, [&](double fraction, std::string_view) {
    if (!updates.empty()) assert(fraction >= updates.back());
    updates.push_back(fraction);
  }, kTest);
  assert(!updates.empty() && updates.back() == 1);
  assert(IsReady(dest, kTest) && fs::is_regular_file(ready));
  assert(Read(dest / "game/data/Game.txt") == "ab");
  assert(!fs::exists(dest / "game/$SystemUpdate"));
  assert(Read(file) == "ab");
  assert(!fs::equivalent(file, dest / "game/data/Game.txt"));
  std::string last;
  Prepare(dest, {}, [&](double, std::string_view label) { last = label; }, kTest);
  assert(last == "Already built");
  Put(dest / "game/default.xex", "fake");
  assert(!IsReady(dest, kTest));
  Refuse([&] { Prepare(dest, {}, {}, kTest); });
  Prepare(dest, disc, {}, kTest);
  assert(IsReady(dest, kTest));
  assert(Read(dest / "user/progress") == "save");
  Put(root / "other/game/valuables", "keep");
  Refuse([&] { Prepare(root / "other", disc, {}, kTest); });
  assert(Read(root / "other/game/valuables") == "keep");

  const auto migration = root / "migration";
  const auto installed = migration / "game";
  const std::string table = "data/Text/ENG/defaulttexttable0000_eng.txt";
  constexpr auto old_text = "1957 \"4x\"\r\n";
  constexpr auto new_text = "1957 \"4x\"\r\n1958 \"Draw distance\"\r\n1959 \"1x\"\r\n";
  auto next = kTest;
  next.previous_index = "da88779ec4aff5b52d5f1250442199391d039175105311aa92dc849e6e953c45";
  next.previous_files.emplace(table, PreviousFile{
      "25529dd12f471c1e91d7b373984bb59748126ec373c4845c16d2f9e137c61aa4", 11});
  next.prepared_index = "2339f7ee04ad9de844a9b50beccd2bd2a3ff8c4572334a8e02109b9504fead00";
  next.key_files[table] = "0ced43be341a5fa0cabfe53ddcb799b28d35a0281184743c57c0d69837b8c087";
  const auto old_stamp = next.previous_index + "\n";
  Put(installed / ".n3-ready", old_stamp.c_str());
  Put(installed / "default.xex", "test");
  Put(installed / "sidecar", "keep sidecar");
  Put(migration / "user/preferences", "keep options");
  Put(installed / table, "1957 \"??\"\r\n");
  assert(!CanUpgrade(migration, next));
  Refuse<WrongInput>([&] { Prepare(migration, {}, {}, next); });
  assert(Read(installed / table) == "1957 \"??\"\r\n");
  Put(installed / table, old_text);
  assert(CanUpgrade(migration, next));
  Refuse([&] {
    Prepare(migration, {}, [](double progress, std::string_view) {
      if (progress > 0 && progress < 1) throw std::runtime_error("Cancelled");
    }, next);
  });
  assert(Read(installed / table) == old_text);
  assert(Read(installed / ".n3-ready") == old_stamp);
  Prepare(migration, {}, {}, next);
  assert(IsReady(migration, next) && !CanUpgrade(migration, next));
  assert(Read(installed / table) == new_text);

  // Simulate an interruption after replacement and before sealing.
  Put(installed / ".n3-ready", old_stamp.c_str());
  Put(installed / "data/unexpected", "keep");
  assert(!CanUpgrade(migration, next));
  fs::remove(installed / "data/unexpected");
  assert(CanUpgrade(migration, next) && !IsReady(migration, next));
  Prepare(migration, {}, {}, next);
  assert(IsReady(migration, next) && !CanUpgrade(migration, next));
  Prepare(migration, {}, {}, next);
  assert(Read(installed / table) == new_text);
  assert(Read(migration / "user/preferences") == "keep options");
  assert(Read(installed / "sidecar") == "keep sidecar");

  std::error_code ec;
  fs::create_directory_symlink(disc, root / "alias", ec);
  if (!ec) {
    Refuse([&] { Prepare(root / "alias", disc, {}, kTest); });
    fs::remove(root / "alias");
    fs::create_directory_symlink(disc, dest / "game/data/link");
    assert(!IsReady(dest, kTest));
    fs::remove(dest / "game/data/link");
    fs::create_directory_symlink(disc, disc / "data/link");
    Refuse([&] { Prepare(root / "bad", disc, {}, kTest); });
    fs::remove(disc / "data/link");
  }
  assert(Read(file) == "ab");
  fs::remove_all(root);
}

#include "setup/import.h"

#include "recomp/xenos_write_guard.h"
#include "recomp/xex_guard.h"
#include "settings/resolution_profile_lock.h"
#include "setup/menu.h"
#include "sha256.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fstream>
#include <memory>
#include <set>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace n3::setup {
namespace fs = std::filesystem;

const Edition& SupportedEdition() {
  // The index covers names and sizes. The content digest also includes each
  // file's SHA-256, independent of ISO padding and the console system update.
  static const Edition edition{
      "9de3ca98658268951f94937ab3197f2eba0fd9aaec37bd260b6eac254220bfda",
      "6a290cca42bc2a73e88dd58fc2b5304f29742c26642f88095cb642e50ae0d36c",
      "bbf786024acfdbf63488197ac55efa0e0d60c1684fedde6860ea21105e0237ea",
      {{"default.xex", std::string(kSupportedXexSha256)},
       {"data/Menu/uioption.uitb", "b3ba8b33588530ce36cfda5e3f5914a941461e33e33aea3b3714044e49918ddd"},
       {"data/Text/ENG/defaulttexttable0000_eng.txt", "3f8d96ef7675d9d1abafca3b97679bc5e9eae1cc4802e9a5cd1194409aa9a59b"},
       {"data/Text/FRA/defaulttexttable0000_fra.txt", "cf65dd4092942d42e107c5f89c2183baf5ca39c2a001dd36c1a3dab49043fe3f"},
       {"data/Text/GER/defaulttexttable0000_ger.txt", "3bc852db5323b1f8bc9abcf360993f89e51f9a562f37c013c6adcf68bec64810"},
       {"data/Text/ITA/defaulttexttable0000_ita.txt", "80f07f5e713407f953c17d632665a1887b21c8fc8a3b39ecf6758ed559beef0f"},
       {"data/Text/SPA/defaulttexttable0000_spa.txt", "63e7bbe98c6071f89d5a7032de519ad031fb27017442bd2f7cd56e5fb0f23f86"}}};
  return edition;
}

namespace {
constexpr auto kCopy = "Choose the complete, unmodified USA / Europe Xbox 360 copy of Ninety-Nine Nights.";
constexpr auto kWrite = "Cannot write the private game copy. Check free space and write permissions.";
constexpr auto kStage = ".n3-import-v1";
constexpr auto kOwner = "N3 private import 1\n";
constexpr auto kReady = ".n3-ready";

void Say(const Progress& progress, double fraction, std::string_view text) {
  if (progress) progress(fraction, text);
}

bool Exists(const fs::path& path) {
  return fs::exists(fs::symlink_status(path));
}

void NoLink(const fs::path& path) {
#ifdef _WIN32
  const auto flags = GetFileAttributesW(path.c_str());
  if (flags != INVALID_FILE_ATTRIBUTES && (flags & FILE_ATTRIBUTE_REPARSE_POINT))
    throw WrongInput("Choose a regular folder without junctions or links.");
#endif
  if (fs::is_symlink(fs::symlink_status(path)))
    throw WrongInput("Choose a regular folder without symbolic links.");
}

std::string Relative(const fs::path& path) {
  auto name = path.generic_u8string();
  return {name.begin(), name.end()};
}

// Do not follow links, patch files, or include disc updates, saves and sidecars.
Files IndexFolder(const fs::path& root) {
  NoLink(root);
  Files files;
  std::size_t entries = 0;
  for (const auto& entry : fs::directory_iterator(root)) {
    const auto name = Relative(entry.path().filename());
    if (Lower(name) == "default.xexp")
      throw WrongInput("The selected folder contains default.xexp. Use the unpatched disc.");
    if (name != "data" && name != "default.xex") continue;
    NoLink(entry.path());
    if (name == "default.xex") {
      if (!entry.is_regular_file()) throw WrongInput(kCopy);
      files.emplace(name, Extent{0, entry.file_size()});
      continue;
    }
    if (!entry.is_directory()) throw WrongInput(kCopy);
    for (const auto& item : fs::recursive_directory_iterator(entry.path())) {
      NoLink(item.path());
      if (++entries > 16384) throw WrongInput(kCopy);
      CheckName(Relative(item.path().filename()));
      if (item.is_directory()) continue;
      if (!item.is_regular_file()) throw WrongInput(kCopy);
      files.emplace(Relative(item.path().lexically_relative(root)), Extent{0, item.file_size()});
    }
  }
  return files;
}

std::string Record(const std::string& name, const Extent& extent) {
  return name + "\t" + std::to_string(extent.size) + "\n";
}
std::string IndexHash(const Files& files) {
  sha256::SHA256 hash;
  for (const auto& [name, extent] : files) {
    auto line = Record(name, extent);
    hash.add(line.data(), line.size());
  }
  return hash.getHash();
}

bool Matches(const fs::path& path, std::string_view value) {
  NoLink(path);
  if (!fs::is_regular_file(path) || fs::file_size(path) != value.size()) return false;
  std::ifstream input(path, std::ios::binary);
  std::string content(value.size(), '\0');
  return input.read(content.data(), static_cast<std::streamsize>(content.size())) && content == value;
}

bool Verified(const fs::path& dir, const Edition& edition) {
  if (IndexHash(IndexFolder(dir)) != edition.prepared_index) return false;
  std::string error;
  for (const auto& [name, expected] : edition.key_files)
    if (!VerifyFileSha256(dir / name, expected, error)) return false;
  return true;
}

class Source {
 public:
  Source(fs::path input, const Edition& edition) : input_(std::move(input)) {
    NoLink(input_);
    if (fs::is_directory(input_)) {
      files = IndexFolder(input_);
    } else if (fs::is_regular_file(input_)) {
      image_.open(input_, std::ios::binary);
      if (!image_) throw WrongInput("Could not open the disc image.");
      files = ReadDisc(image_, fs::file_size(input_));
    } else {
      throw WrongInput("Choose your Xbox 360 ISO or the folder containing default.xex.");
    }
    if (IndexHash(files) != edition.original_index) throw WrongInput(kCopy);
    for (const auto& [_, extent] : files) total += extent.size;
    std::string xex(static_cast<std::size_t>(files.at("default.xex").size), '\0');
    auto& in = Open("default.xex");
    if (!in.read(xex.data(), static_cast<std::streamsize>(xex.size())) ||
        sha256::SHA256{}(xex) != edition.key_files.at("default.xex"))
      throw WrongInput("Unsupported default.xex. Use the USA / Europe edition (media ID 5D48689C).");
  }

  std::istream& Open(const std::string& name) {
    if (image_.is_open()) {
      if (!image_.seekg(static_cast<std::streamoff>(files.at(name).offset))) throw WrongInput(kCopy);
      return image_;
    }
    const auto path = input_ / name;
    NoLink(path);
    file_ = std::ifstream(path, std::ios::binary);
    if (!file_) throw WrongInput("A game file could not be opened. Check your extracted folder.");
    return file_;
  }
  Files files;
  std::uint64_t total = 0;

 private:
  fs::path input_;
  std::ifstream image_, file_;
};

// Every output is a new file. A previous interrupted copy is unlinked only
// after checking the staging owner, its inventory and every parent directory.
class Output {
 public:
  explicit Output(const fs::path& path) {
#ifdef _WIN32
    if (_wfopen_s(&file_, path.c_str(), L"wbx")) file_ = nullptr;
#else
    file_ = std::fopen(path.c_str(), "wbx");
#endif
    if (!file_) throw std::runtime_error(kWrite);
  }
  Output(const Output&) = delete;
  Output& operator=(const Output&) = delete;
  ~Output() { if (file_) std::fclose(file_); }
  void Write(std::string_view bytes) {
    if (std::fwrite(bytes.data(), 1, bytes.size(), file_) != bytes.size())
      throw std::runtime_error(kWrite);
  }
  void Finish() {
    auto* f = file_;
    file_ = nullptr;
    if (std::fclose(f) != 0) throw std::runtime_error(kWrite);
  }
 private:
  std::FILE* file_ = nullptr;
};

void WriteMarker(const fs::path& path, std::string_view value) {
  Output out(path);
  out.Write(value);
  out.Finish();
}

void StartStage(const fs::path& stage, const Files& files) {
  NoLink(stage);
  if (fs::create_directory(stage) || fs::is_empty(stage)) {
    WriteMarker(stage / ".n3-owner", kOwner);
    return;
  }
  if (!Matches(stage / ".n3-owner", kOwner))
    throw std::runtime_error("The import folder is in use. Move .n3-import-v1 aside and retry.");
  std::set<std::string> directories;
  for (const auto& [name, _] : files)
    for (auto parent = fs::path(name).parent_path(); !parent.empty(); parent = parent.parent_path())
      directories.insert(Relative(parent));
  std::vector<fs::path> old;
  for (const auto& item : fs::recursive_directory_iterator(stage)) {
    NoLink(item.path());
    const auto name = Relative(item.path().lexically_relative(stage));
    if (item.is_directory() && directories.contains(name)) continue;
    if (!item.is_regular_file() || !(files.contains(name) || name == kReady || name == ".n3-owner"))
      throw std::runtime_error("Unexpected files in .n3-import-v1. Move that folder aside and retry.");
    if (name != ".n3-owner") old.push_back(item.path());
  }
  for (const auto& path : old) fs::remove(path);
}

void Copy(Source& source, const fs::path& stage, const Edition& edition, const Progress& progress) {
  if (fs::space(stage).available < source.total + 32 * 1024 * 1024)
    throw std::runtime_error("Free 6 GiB in the game library and try again.");
  std::vector<char> buffer(1024 * 1024);
  std::uint64_t copied = 0;
  int step = 0;
  sha256::SHA256 contents;
  for (const auto& [name, extent] : source.files) {
    auto& in = source.Open(name);
    const auto path = stage / name;
    fs::create_directories(path.parent_path());
    Output out(path);
    const bool modify = name != "default.xex" && edition.key_files.contains(name);
    std::string original;
    sha256::SHA256 hash;
    auto left = extent.size;
    while (left) {
      const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(left, buffer.size()));
      if (!in.read(buffer.data(), static_cast<std::streamsize>(count))) throw WrongInput(kCopy);
      hash.add(buffer.data(), count);
      if (modify)
        original.append(buffer.data(), count);
      else
        out.Write({buffer.data(), count});
      left -= count;
      copied += count;
      int percent = static_cast<int>(copied * 95 / source.total);
      if (percent > step) {
        step = percent;
        Say(progress, 0.02 + step * 0.01, "Checking and copying game files");
      }
    }
    const auto record = Record(name, extent) + hash.getHash() + "\n";
    contents.add(record.data(), record.size());
    if (modify) {
      if (name == "data/Menu/uioption.uitb")
        out.Write(PrepareMenu(original));
      else
        out.Write(PrepareLanguage(original, name.substr(10, 3)));
    }
    out.Finish();
  }
  if (contents.getHash() != edition.original_contents)
    throw WrongInput("A game file differs from the supported disc. Use a complete unmodified copy.");
  Say(progress, 0.98, "Verifying the Video menu and language tables");
  if (!Verified(stage, edition)) throw std::runtime_error("Could not verify the prepared game files.");
}
}  // namespace

bool IsReady(const fs::path& data, const Edition& edition) {
  try {
    const auto game = data / "game";
    NoLink(data);
    NoLink(game);
    return Matches(game / kReady, edition.prepared_index + "\n") && Verified(game, edition);
  } catch (const std::exception&) {
    return false;
  }
}

void Prepare(const fs::path& data, const fs::path& source, const Progress& progress,
             const Edition& edition) {
  if (data.empty() || !recomp::GameDataAround(data).empty())
    throw std::runtime_error("Choose a library outside the original game folder.");
  NoLink(data);
  fs::create_directories(data);
  settings::ResolutionProfileLock lock;
  if (!lock.Acquire(data)) throw std::runtime_error("Cannot lock the data folder. Close other copies and check permissions.");
  Say(progress, 0, "Checking your copy");
  std::unique_ptr<Source> input;
  if (!source.empty()) input = std::make_unique<Source>(source, edition);
  if (IsReady(data, edition)) {
    Say(progress, 1, "Already built");
    return;
  }
  if (!input) throw WrongInput("Select your original Xbox 360 ISO or extracted folder to prepare the game.");
  const auto game = data / "game";
  const auto stage = data / kStage;
  const auto previous = data / "game.previous";
  NoLink(game);
  const bool replacing = Exists(game);
  if (replacing && (!Matches(game / ".n3-owner", kOwner) || Exists(previous)))
    throw std::runtime_error("Keep your existing files. Move the game folder out of recompdata and retry.");
  StartStage(stage, input->files);
  Copy(*input, stage, edition, progress);
  WriteMarker(stage / kReady, edition.prepared_index + "\n");
  if (replacing) fs::rename(game, previous);
  try {
    fs::rename(stage, game);
  } catch (...) {
    if (replacing) fs::rename(previous, game);
    throw;
  }
  Say(progress, 1, "Ready to play");
}
}  // namespace n3::setup

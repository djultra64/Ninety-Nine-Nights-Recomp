#include "recomp/campaign_preparer.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <fstream>
#include <map>
#include <system_error>
#include <thread>
#include <utility>

namespace n3::recomp {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kReadyFile = "ready";
constexpr std::string_view kMagic = "N3VKREADY1 ";
// run.py ends with this under a Python older than the preparer needs.
constexpr int kOldPython = 3;

std::string Utf8(const fs::path& path) {
  const auto text = path.u8string();
  return {text.begin(), text.end()};
}

// Neither a link nor a Windows junction.
bool RealFolder(const fs::path& folder) {
  std::error_code code;
  return fs::is_directory(fs::symlink_status(folder, code));
}

// The regular files of the folder and their sizes, without the list itself.
// Nothing when it holds anything else: a link could lead out of the cache.
std::optional<std::map<std::string, std::uintmax_t>> Files(const fs::path& folder) {
  std::error_code code;
  if (!RealFolder(folder)) return std::nullopt;
  std::map<std::string, std::uintmax_t> files;
  fs::directory_iterator entry(folder, code);
  for (; !code && entry != fs::directory_iterator(); entry.increment(code)) {
    if (!fs::is_regular_file(entry->symlink_status(code)) || code) return std::nullopt;
    const auto name = Utf8(entry->path().filename());
    const auto size = fs::file_size(entry->path(), code);
    if (code) return std::nullopt;
    if (name != kReadyFile) files.emplace(name, size);
  }
  if (code) return std::nullopt;
  return files;
}

std::string List(const std::map<std::string, std::uintmax_t>& files, std::string_view recipe) {
  std::string text = std::string(kMagic).append(recipe) + "\n";
  for (const auto& [name, size] : files) text += std::to_string(size) + " " + name + "\n";
  return text;
}

// Only folders with the names this file gives, and never through a link.
void RemoveOthers(const fs::path& root, const fs::path& keep) {
  const auto ours = [](const std::string& name) {
    return name.starts_with(".new-") ||
           (name.size() == 16 && name.find_first_not_of("0123456789abcdef") == std::string::npos);
  };
  if (!RealFolder(root)) return;
  std::error_code code;
  std::vector<fs::path> old;
  fs::directory_iterator entry(root, code);
  for (; !code && entry != fs::directory_iterator(); entry.increment(code)) {
    std::error_code ignored;
    if (entry->path().filename() != keep.filename() && ours(Utf8(entry->path().filename())) &&
        fs::is_directory(entry->symlink_status(ignored)))
      old.push_back(entry->path());
  }
  for (const auto& folder : old) fs::remove_all(folder, code);
}

}  // namespace

int CampaignJobs(int cores, int memory_mib) {
  // Each process was seen to take 450 MiB. Half of the memory stays free.
  return std::clamp(std::min(cores - 1, memory_mib / 1400), 1, 8);
}

fs::path CampaignFolder(const CampaignSetup& setup) {
  return setup.root / setup.recipe.substr(0, 16);
}

bool CampaignReady(const fs::path& folder, std::string_view recipe) {
  const auto files = Files(folder);
  if (!files || files->empty() || recipe.empty()) return false;
  std::ifstream in(folder / kReadyFile, std::ios::binary);
  const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  return text == List(*files, recipe);
}

bool SealCampaign(const fs::path& folder, std::string_view recipe) {
  const auto files = Files(folder);
  if (!files || !files->contains("particles.n3fx") || !files->contains("manifest.json"))
    return false;
  const auto count = [&](std::string_view suffix) {
    return std::ranges::count_if(
        *files, [&](const auto& file) { return file.second && file.first.ends_with(suffix); });
  };
  if (count(".n3scene") != kCampaignMaps || count(".n3trail") != kCampaignTrails) return false;
  std::ofstream out(folder / kReadyFile, std::ios::binary);
  out << List(*files, recipe);
  out.close();
  return out.good();
}

void UnsealCampaign(const fs::path& folder) {
  std::error_code code;
  if (RealFolder(folder)) fs::remove(folder / kReadyFile, code);
}

void RemoveOtherCampaigns(const CampaignSetup& setup) {
  RemoveOthers(setup.root, CampaignFolder(setup));
}

namespace {

CampaignFault Make(const CampaignSetup& setup, const CampaignWork& work, const fs::path& folder) {
  std::error_code code;
  // A preparer of another build would fill the folder of this one.
  std::ifstream recipe(setup.preparer / "recipe", std::ios::binary);
  std::string shipped;
  if (!(recipe >> shipped) || shipped != setup.recipe ||
      !fs::is_regular_file(setup.preparer / "run.py", code)) {
    work.log("N3 campaign preparation: the preparer beside the program is missing or not its own");
    return CampaignFault::Preparer;
  }
  fs::create_directories(setup.root, code);
  if (!RealFolder(setup.root)) {
    work.log("N3 campaign preparation: " + Utf8(setup.root) + " is not a folder of its own");
    return CampaignFault::Data;
  }
  RemoveOtherCampaigns(setup);
  const auto room = fs::space(setup.root, code);
  if (code) {
    work.log("N3 campaign preparation cannot use its folder: " + code.message());
    return CampaignFault::Data;
  }
  if (room.available < setup.needed_bytes) return CampaignFault::Space;

  std::deque<std::string> said;  // the last lines, for the log
  int done = 0;
  const auto line = [&](std::string_view text) {
    if (text.ends_with(" prepared")) {
      work.progress(++done);
      return;
    }
    if (text.empty()) return;
    said.emplace_back(text.substr(0, 400));
    if (said.size() > 20) said.pop_front();
  };
  std::vector<std::string> pythons;
  for (const char* name : {"python/bin/python3", "python/python.exe"}) {
    if (fs::is_regular_file(setup.preparer / name, code))
      pythons.push_back(Utf8(setup.preparer / name));
  }
#ifdef _WIN32
  pythons.push_back("python.exe");
#else
  // The system's own before the first of the PATH, which a launcher may change.
  if (fs::is_regular_file("/usr/bin/python3", code)) pythons.push_back("/usr/bin/python3");
#endif
  pythons.push_back("python3");
  std::optional<int> result;
  for (const auto& python : pythons) {
    result = work.run({python, "-B", "-E", "-s", "-X", "utf8", Utf8(setup.preparer / "run.py"),
                       Utf8(setup.data), Utf8(folder), "--jobs", std::to_string(setup.jobs)},
                      line, work.stopping);
    if (work.stopping()) return CampaignFault::Stopped;
    if (result && result != kOldPython) break;
    work.log("N3 campaign preparation: " + python +
             (result ? " is older than Python 3.11" : " could not start"));
    result.reset();
  }
  if (!result) return CampaignFault::Python;
  if (*result != 0 || done != kCampaignMaps || !SealCampaign(folder, setup.recipe)) {
    work.log("N3 campaign preparation ended with " + std::to_string(*result) + " after " +
             std::to_string(done) + " maps");
    for (const auto& text : said) work.log("N3 campaign preparation: " + text);
    // Other programs write too, and a full disk has its own advice.
    const auto left = fs::space(setup.root, code);
    return !code && left.available < 16'000'000 ? CampaignFault::Space : CampaignFault::Data;
  }
  const auto target = CampaignFolder(setup);
  fs::remove_all(target, code);
  fs::rename(folder, target, code);
  if (code) {
    work.log("N3 campaign preparation could not publish its folder: " + code.message());
    return CampaignFault::Data;
  }
  return CampaignFault::None;
}

}  // namespace

CampaignFault PrepareCampaign(const CampaignSetup& setup, const CampaignWork& work) {
  // The name differs between runs, so that nothing old can stand in for it.
  const auto folder =
      setup.root / (".new-" + std::to_string(static_cast<unsigned long long>(
                                  std::chrono::system_clock::now().time_since_epoch().count())));
  auto fault = CampaignFault::Data;
  try {
    fault = Make(setup, work, folder);
  } catch (const std::exception& error) {
    work.log(std::string("N3 campaign preparation: ") + error.what());
  }
  // A worker killed a moment ago may still finish a file in it. What stays after
  // this goes at the next start.
  std::error_code code;
  for (int i = 0; fault != CampaignFault::None && RealFolder(setup.root) && i < 30; ++i) {
    fs::remove_all(folder, code);
    if (!code) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return fault;
}

}  // namespace n3::recomp

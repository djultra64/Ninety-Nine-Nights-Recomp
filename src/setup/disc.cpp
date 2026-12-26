// Read a directory index without extracting anything. XDVDFS layout:
// https://xboxdevwiki.net/XDVDFS . This port needs just default.xex and data/.
#include "setup/disc.h"

#include <array>
#include <set>
#include <utility>
#include <vector>

namespace n3::setup {
std::string Lower(std::string_view name) {
  std::string out(name);
  for (auto& c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
  return out;
}

void CheckName(std::string_view name) {
  constexpr auto bad = "Unsupported file name in the game. Choose an unmodified copy.";
  if (name.empty() || name.size() > 255 || name.back() == ' ' || name.back() == '.')
    throw WrongInput(bad);
  for (unsigned char c : name)
    if (c < 32 || c > 126 || std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos)
      throw WrongInput(bad);
  const auto base = Lower(name.substr(0, name.find('.')));
  if (base == "con" || base == "nul" || base == "prn" || base == "aux" ||
      (base.size() == 4 && (base.starts_with("com") || base.starts_with("lpt")) &&
       base[3] >= '0' && base[3] <= '9'))
    throw WrongInput(bad);
}

namespace {
constexpr std::uint64_t kSector = 2048;
constexpr std::string_view kSignature = "MICROSOFT*XBOX*MEDIA";
constexpr auto kInvalid = "The Xbox 360 disc directory is damaged or incomplete.";

std::uint32_t Number(const char* p, int count = 4) {
  std::uint32_t result = 0;
  for (int i = 0; i < count; ++i)
    result |= std::uint32_t(static_cast<unsigned char>(p[i])) << (8 * i);
  return result;
}

bool Fits(std::uint64_t bytes, std::uint64_t start, std::uint64_t size) {
  return start <= bytes && size <= bytes - start;
}

std::string Read(std::istream& f, std::uint64_t pos, std::size_t size) {
  std::string data(size, '\0');
  if (!f.seekg(static_cast<std::streamoff>(pos)).read(data.data(), static_cast<std::streamsize>(size)))
    throw WrongInput(kInvalid);
  return data;
}

struct Directory {
  std::string path;
  std::uint64_t pos;
  std::uint32_t size;
};
}  // namespace

Files ReadDisc(std::istream& input, std::uint64_t bytes) {
  std::vector<Directory> directories;
  std::uint64_t partition = 0;
  // Extracted XISOs, XGD3 and XGD2 game partitions.
  for (auto base : {0u, 0x02080000u, 0x0fd90000u}) {
    const auto pos = base + 32 * kSector;
    if (!Fits(bytes, pos, kSector)) continue;
    auto volume = Read(input, pos, kSector);
    if (!volume.starts_with(kSignature) || !volume.ends_with(kSignature)) continue;
    partition = base;
    directories.push_back({"", base + kSector * Number(volume.data() + 20),
                           Number(volume.data() + 24)});
    break;
  }
  if (directories.empty())
    throw WrongInput("Choose an Xbox 360 ISO or the extracted folder containing default.xex.");

  Files files;
  std::set<std::uint64_t> tables;
  std::set<std::string> names;
  std::uint64_t table_bytes = 0;
  while (!directories.empty()) {
    const auto dir = std::move(directories.back());
    directories.pop_back();
    table_bytes += dir.size;
    if (!tables.insert(dir.pos).second || !Fits(bytes, dir.pos, dir.size) ||
        dir.size < 14 || dir.size > 4 * 1024 * 1024 || table_bytes > 32 * 1024 * 1024)
      throw WrongInput(kInvalid);
    const auto table = Read(input, dir.pos, dir.size);
    std::set<std::uint32_t> visited;
    std::vector<std::uint32_t> pending{0};
    while (!pending.empty()) {
      const auto at = pending.back();
      pending.pop_back();
      if (!visited.insert(at).second || !Fits(table.size(), at, 14)) throw WrongInput(kInvalid);
      const char* node = table.data() + at;
      // Child links are offsets in four-byte units within this directory.
      for (int shift : {0, 2})
        if (auto next = Number(node + shift, 2)) pending.push_back(next * 4);
      const auto length = Number(node + 13, 1);
      if (!Fits(table.size(), at + 14, length)) throw WrongInput(kInvalid);
      const std::string name(node + 14, length);
      CheckName(name);
      const std::string path = dir.path + name;
      const auto key = Lower(path);
      if (path.size() > 512 || names.size() >= 16384 || !names.insert(key).second)
        throw WrongInput(kInvalid);
      if (key == "default.xexp") throw WrongInput("Use an unpatched copy without default.xexp.");
      if (dir.path.empty() && key != "data" && key != "default.xex") continue;
      const auto pos = partition + kSector * Number(node + 4);
      const auto size = Number(node + 8);
      if (!Fits(bytes, pos, size)) throw WrongInput(kInvalid);
      if ((node[12] & 0x10) != 0) {
        if (size) directories.push_back({path + "/", pos, size});
      } else {
        files.emplace(path, Extent{pos, size});
      }
    }
  }
  if (!files.contains("default.xex")) throw WrongInput("The disc has no default.xex.");
  return files;
}
}  // namespace n3::setup

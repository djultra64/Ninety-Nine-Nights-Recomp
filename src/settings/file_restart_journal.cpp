#include "settings/file_restart_journal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace n3::settings {
namespace {
constexpr std::size_t kMaxRecordBytes = 256;
std::atomic<std::uint64_t> sequence{0};

struct ReadRecord {
  JournalStatus status;
  std::string text;
};

bool Valid(Resolution value) {
  return value.width > 0 && value.height > 0 && value.width <= 8192 && value.height <= 8192;
}

bool DirectoryReady(const std::filesystem::path& path) {
  std::error_code ec;
  std::filesystem::create_directories(path, ec);
  if (ec) return false;
  const auto status = std::filesystem::symlink_status(path, ec);
  return !ec && std::filesystem::is_directory(status) && !std::filesystem::is_symlink(status);
}

#ifdef _WIN32
ReadRecord Read(const std::filesystem::path& path) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (h == INVALID_HANDLE_VALUE)
    return {GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND
                ? JournalStatus::Empty : JournalStatus::IoError, {}};
  BY_HANDLE_FILE_INFORMATION info{};
  LARGE_INTEGER size{};
  if (GetFileType(h) != FILE_TYPE_DISK || !GetFileInformationByHandle(h, &info) ||
      (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
      !GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > kMaxRecordBytes) {
    CloseHandle(h);
    return {JournalStatus::Corrupt, {}};
  }
  char data[kMaxRecordBytes + 1]{};
  DWORD count = 0;
  const bool ok = ReadFile(h, data, sizeof(data), &count, nullptr) != 0;
  CloseHandle(h);
  if (!ok) return {JournalStatus::IoError, {}};
  if (count > kMaxRecordBytes) return {JournalStatus::Corrupt, {}};
  return {JournalStatus::Present, std::string(data, count)};
}

bool AtomicWrite(const std::filesystem::path& directory, const wchar_t* name,
                 const std::string& content) {
  if (!DirectoryReady(directory)) return false;
  for (int attempt = 0; attempt < 32; ++attempt) {
    const auto tmp = directory / (L".n3-tmp-" + std::to_wstring(GetCurrentProcessId()) +
                                  L"-" + std::to_wstring(sequence.fetch_add(1)));
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      if (GetLastError() == ERROR_FILE_EXISTS) continue;
      return false;
    }
    DWORD count = 0;
    const bool written = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &count,
                                   nullptr) && count == content.size() && FlushFileBuffers(h);
    const bool closed = CloseHandle(h) != 0;
    if (!written || !closed) { DeleteFileW(tmp.c_str()); return false; }
    const auto dest = directory / name;
    if (!MoveFileExW(tmp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
      DeleteFileW(tmp.c_str());
      return false;
    }
    return true;
  }
  return false;
}

bool ClearPending(const std::filesystem::path& directory) {
  if (DeleteFileW((directory / L"resolution.pending").c_str())) return true;
  return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
}
#else
ReadRecord Read(const std::filesystem::path& path) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
  if (fd < 0) {
    if (errno == ENOENT) return {JournalStatus::Empty, {}};
    if (errno == ELOOP) return {JournalStatus::Corrupt, {}};
    return {JournalStatus::IoError, {}};
  }
  struct stat info{};
  if (fstat(fd, &info) != 0) { close(fd); return {JournalStatus::IoError, {}}; }
  if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
      static_cast<std::uintmax_t>(info.st_size) > kMaxRecordBytes) {
    close(fd);
    return {JournalStatus::Corrupt, {}};
  }
  char data[kMaxRecordBytes + 1]{};
  std::size_t used = 0;
  while (used < sizeof(data)) {
    const auto count = read(fd, data + used, sizeof(data) - used);
    if (count < 0 && errno == EINTR) continue;
    if (count < 0) { close(fd); return {JournalStatus::IoError, {}}; }
    if (!count) break;
    used += static_cast<std::size_t>(count);
  }
  close(fd);
  if (used > kMaxRecordBytes) return {JournalStatus::Corrupt, {}};
  return {JournalStatus::Present, std::string(data, used)};
}

bool AtomicWrite(const std::filesystem::path& directory, const char* name,
                 const std::string& content) {
  if (!DirectoryReady(directory)) return false;
  const int dir = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (dir < 0) return false;
  for (int attempt = 0; attempt < 32; ++attempt) {
    const auto tmp = ".n3-tmp-" + std::to_string(getpid()) + "-" +
                     std::to_string(sequence.fetch_add(1));
    const int fd = openat(dir, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) { if (errno == EEXIST) continue; close(dir); return false; }
    std::size_t written = 0;
    bool ok = true;
    while (written < content.size()) {
      const auto count = write(fd, content.data() + written, content.size() - written);
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) { ok = false; break; }
      written += static_cast<std::size_t>(count);
    }
    if (ok && fsync(fd) != 0) ok = false;
    if (close(fd) != 0) ok = false;
    if (ok && renameat(dir, tmp.c_str(), dir, name) != 0) ok = false;
    if (!ok) { unlinkat(dir, tmp.c_str(), 0); close(dir); return false; }
    // The rename may already have occurred if this reports a durability error;
    // the state machine must treat a failed write as potentially applied.
    ok = fsync(dir) == 0;
    close(dir);
    return ok;
  }
  close(dir);
  return false;
}

bool ClearPending(const std::filesystem::path& directory) {
  const int dir = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (dir < 0) return errno == ENOENT;
  if (unlinkat(dir, "resolution.pending", 0) != 0 && errno != ENOENT) {
    close(dir); return false;
  }
  const bool ok = fsync(dir) == 0;
  close(dir);
  return ok;
}
#endif

bool End(std::istringstream& stream) {
  stream >> std::ws;
  return stream.eof();
}

constexpr Resolution kFourK{3840, 2160};
// Indexed by AntiAliasing.
constexpr std::array<const char*, 3> kAaNames{"off", "fxaa", "ssaa"};
// Indexed by DisplayMode.
constexpr std::array<const char*, 2> kModeNames{"fullscreen", "windowed"};
constexpr std::array<const char*, 5> kLanguageNames{"en", "de", "fr", "es", "it"};
constexpr std::array<const char*, 2> kVsyncNames{"off", "on"};
constexpr std::array<const char*, 5> kAnisotropicNames{"off", "2", "4", "8", "16"};
constexpr std::array<const char*, 3> kDrawDistanceNames{"1", "1.5", "2"};
constexpr std::array<const char*, 3> kMinimapNames{"100", "125", "150"};

AntiAliasing Allowed(Resolution output, AntiAliasing aa) {
  return output == kFourK && aa == AntiAliasing::Ssaa ? AntiAliasing::Off : aa;
}

template <typename Value, std::size_t Count>
bool Named(Value value, const std::array<const char*, Count>& names) {
  return static_cast<std::size_t>(value) < names.size();
}

// The value one of these names spells, or nothing.
template <typename Value, std::size_t Count>
std::optional<Value> Parse(const std::array<const char*, Count>& names, const std::string& name) {
  const auto found = std::find(names.begin(), names.end(), name);
  if (found == names.end()) return std::nullopt;
  return static_cast<Value>(found - names.begin());
}

struct StableRecord {
  Resolution output{};
  std::optional<AntiAliasing> aa{};    // N3S2 and later.
  std::optional<DisplayMode> mode{};   // N3S3 and later.
  std::optional<Language> language{};  // N3S4 and later.
  bool vsync = true;
  Anisotropic anisotropic = Anisotropic::X4;
  DrawDistance draw_distance = DrawDistance::X1;  // N3S6.
  MinimapSize minimap_size = MinimapSize::X100;   // N3S6.
};

// A whole token of decimal digits: no sign and nothing attached.
std::optional<std::uint32_t> Dimension(const std::string& token) {
  std::uint32_t value = 0;
  const auto end = token.data() + token.size();
  const auto [stop, error] = std::from_chars(token.data(), end, value);
  if (error != std::errc{} || stop != end) return std::nullopt;
  return value;
}

std::optional<StableRecord> ParseStable(const std::string& text) {
  std::istringstream in(text);
  std::string magic, width_token, height_token;
  if (!(in >> magic >> width_token >> height_token) || magic.size() != 4 ||
      !magic.starts_with("N3S") || magic[3] < '1' || magic[3] > '6')
    return std::nullopt;
  const char version = magic[3];
  const auto width = Dimension(width_token);
  const auto height = Dimension(height_token);
  if (!width || !height) return std::nullopt;
  StableRecord record{{*width, *height}};
  if (version >= '2') {
    std::string name;
    in >> name;
    const auto aa = Parse<AntiAliasing>(kAaNames, name);
    if (!aa) return std::nullopt;
    record.aa = Allowed(record.output, *aa);
  }
  if (version >= '3') {
    std::string name;
    in >> name;
    record.mode = Parse<DisplayMode>(kModeNames, name);
    if (!record.mode) return std::nullopt;
  }
  if (version >= '4') {
    std::string name;
    in >> name;
    record.language = Parse<Language>(kLanguageNames, name);
    if (!record.language) return std::nullopt;
  }
  if (version >= '5') {
    std::string vsync_name, af_name;
    if (!(in >> vsync_name >> af_name)) return std::nullopt;
    const auto vsync = Parse<bool>(kVsyncNames, vsync_name);
    const auto anisotropic = Parse<Anisotropic>(kAnisotropicNames, af_name);
    if (!vsync || !anisotropic) return std::nullopt;
    record.vsync = *vsync;
    record.anisotropic = *anisotropic;
  }
  if (version >= '6') {
    std::string distance_name, minimap_name;
    in >> distance_name >> minimap_name;
    const auto distance = Parse<DrawDistance>(kDrawDistanceNames, distance_name);
    const auto minimap = Parse<MinimapSize>(kMinimapNames, minimap_name);
    if (!distance || !minimap) return std::nullopt;
    record.draw_distance = *distance;
    record.minimap_size = *minimap;
  }
  if (!End(in)) return std::nullopt;
  return record;
}

// Keep the older formats for partial records. An N3S4 input is saved as N3S5,
// and only a draw distance or a minimap size other than the original needs N3S6,
// which earlier builds reject.
bool WriteStable(const std::filesystem::path& directory, const StableRecord& record) {
  const bool extended = record.draw_distance != DrawDistance::X1 ||
                        record.minimap_size != MinimapSize::X100;
  std::string content = record.language ? (extended ? "N3S6 " : "N3S5 ") :
                        record.mode ? "N3S3 " : record.aa ? "N3S2 " : "N3S1 ";
  content += std::to_string(record.output.width) + " " + std::to_string(record.output.height);
  if (record.aa) content += std::string(" ") + kAaNames[static_cast<std::size_t>(*record.aa)];
  if (record.mode) content += std::string(" ") + kModeNames[static_cast<std::size_t>(*record.mode)];
  if (record.language) {
    content += std::string(" ") + kLanguageNames[static_cast<std::size_t>(*record.language)] +
               " " + kVsyncNames[record.vsync] +
               " " + kAnisotropicNames[static_cast<std::size_t>(record.anisotropic)];
    if (extended)
      content += std::string(" ") + kDrawDistanceNames[static_cast<std::size_t>(record.draw_distance)] +
                 " " + kMinimapNames[static_cast<std::size_t>(record.minimap_size)];
  }
  content += "\n";
#ifdef _WIN32
  return AtomicWrite(directory, L"resolution.stable", content);
#else
  return AtomicWrite(directory, "resolution.stable", content);
#endif
}

// A read error prevents a partial update from guessing the omitted choices.
// An absent, corrupt, or unsupported record carries nothing.
std::optional<StableRecord> ReadKept(const std::filesystem::path& directory,
                                     const FileRestartJournal& journal) {
  const auto read = Read(directory / "resolution.stable");
  if (read.status == JournalStatus::IoError) return std::nullopt;
  if (read.status != JournalStatus::Present) return StableRecord{};
  const auto record = ParseStable(read.text);
  if (!record || !journal.Supports(record->output)) return StableRecord{};
  return record;
}
}  // namespace

FileRestartJournal::FileRestartJournal(std::filesystem::path directory,
                                       std::vector<Resolution> supported)
    : directory_(std::move(directory)), supported_(std::move(supported)) {}

bool FileRestartJournal::Supports(Resolution value) const {
  return Valid(value) && std::find(supported_.begin(), supported_.end(), value) != supported_.end();
}

JournalRead FileRestartJournal::Load() {
  const auto read = Read(directory_ / "resolution.pending");
  if (read.status != JournalStatus::Present) return {read.status, std::nullopt};
  std::istringstream in(read.text);
  std::string magic;
  std::uint32_t pw, ph, cw, ch, phase;
  if (!(in >> magic >> pw >> ph >> cw >> ch >> phase) || magic != "N3P1" ||
      phase > 2 || !End(in)) return {JournalStatus::Corrupt, std::nullopt};
  ResolutionPending pending{{pw, ph}, {cw, ch}, static_cast<PendingPhase>(phase)};
  if (!Supports(pending.previous) || !Supports(pending.candidate) ||
      pending.previous == pending.candidate) return {JournalStatus::Corrupt, std::nullopt};
  return {JournalStatus::Present, pending};
}

StableRead FileRestartJournal::LoadStable() {
  const auto read = Read(directory_ / "resolution.stable");
  if (read.status != JournalStatus::Present) return {read.status, std::nullopt};
  const auto record = ParseStable(read.text);
  if (!record || !Supports(record->output)) return {JournalStatus::Corrupt, std::nullopt};
  return {JournalStatus::Present, record->output, record->aa.value_or(AntiAliasing::Off),
          record->mode.value_or(DisplayMode::Fullscreen), record->language.value_or(Language::English),
          record->vsync, record->anisotropic, record->draw_distance,
          record->minimap_size};
}

bool FileRestartJournal::Write(const ResolutionPending& value) {
  const auto phase = static_cast<unsigned>(value.phase);
  if (!Supports(value.previous) || !Supports(value.candidate) ||
      value.previous == value.candidate || phase > 2) return false;
  const auto content = "N3P1 " + std::to_string(value.previous.width) + " " +
      std::to_string(value.previous.height) + " " + std::to_string(value.candidate.width) +
      " " + std::to_string(value.candidate.height) + " " + std::to_string(phase) + "\n";
#ifdef _WIN32
  return AtomicWrite(directory_, L"resolution.pending", content);
#else
  return AtomicWrite(directory_, "resolution.pending", content);
#endif
}

bool FileRestartJournal::SaveStable(Resolution value) {
  if (!Supports(value)) return false;
  auto record = ReadKept(directory_, *this);
  if (!record) return false;
  record->output = value;
  if (record->aa) record->aa = Allowed(value, *record->aa);
  return WriteStable(directory_, *record);
}

bool FileRestartJournal::SaveStableVideo(Resolution output, AntiAliasing aa) {
  if (!Supports(output) || !Named(aa, kAaNames) || Allowed(output, aa) != aa) return false;
  auto record = ReadKept(directory_, *this);
  if (!record) return false;
  record->output = output;
  record->aa = aa;
  return WriteStable(directory_, *record);
}

bool FileRestartJournal::SaveStableVideo(Resolution output, AntiAliasing aa, DisplayMode mode) {
  if (!Supports(output) || !Named(aa, kAaNames) || Allowed(output, aa) != aa ||
      !Named(mode, kModeNames)) return false;
  auto record = ReadKept(directory_, *this);
  if (!record) return false;
  record->output = output;
  record->aa = aa;
  record->mode = mode;
  return WriteStable(directory_, *record);
}

bool FileRestartJournal::SaveStableVideo(Resolution output, AntiAliasing aa, DisplayMode mode,
                                         Language language, bool vsync, Anisotropic anisotropic,
                                         DrawDistance draw_distance, MinimapSize minimap_size) {
  if (!Supports(output) || !Named(aa, kAaNames) || Allowed(output, aa) != aa ||
      !Named(mode, kModeNames) || !Named(language, kLanguageNames) ||
      !Named(anisotropic, kAnisotropicNames) ||
      !Named(draw_distance, kDrawDistanceNames) ||
      !Named(minimap_size, kMinimapNames)) return false;
  return WriteStable(directory_, {output, aa, mode, language, vsync, anisotropic, draw_distance,
                                  minimap_size});
}

bool FileRestartJournal::Clear() { return ClearPending(directory_); }

}  // namespace n3::settings

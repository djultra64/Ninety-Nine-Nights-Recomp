#pragma once

#include "setup/disc.h"

#include <filesystem>
#include <functional>

namespace n3::setup {
struct PreviousFile {
  std::string sha256;
  std::uint64_t size;
};

struct Edition {
  std::string original_index;
  std::string original_contents;
  std::string prepared_index;
  std::map<std::string, std::string> key_files;
  std::string previous_index;
  std::map<std::string, PreviousFile> previous_files;
};
const Edition& SupportedEdition();
using Progress = std::function<void(double, std::string_view)>;

bool IsReady(const std::filesystem::path& data, const Edition& edition = SupportedEdition());
bool CanUpgrade(const std::filesystem::path& data, const Edition& edition = SupportedEdition());
void Prepare(const std::filesystem::path& data, const std::filesystem::path& source,
             const Progress& progress, const Edition& edition = SupportedEdition());
}  // namespace n3::setup

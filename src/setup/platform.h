#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace n3::setup {
struct Cancelled {};

std::filesystem::path ProgramDirectory();
std::filesystem::path ChooseCopy();
void ShowError(const std::string& text);
void BeginProgress();
void UpdateProgress(double fraction, std::string_view text);
void EndProgress();
int Play(const std::filesystem::path& runtime, const std::filesystem::path& data,
         const std::vector<std::string>& options);
int Run(const std::vector<std::string>& args);
}  // namespace n3::setup

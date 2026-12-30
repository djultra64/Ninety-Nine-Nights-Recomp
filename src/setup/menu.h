#pragma once

#include <string>
#include <string_view>

namespace n3::setup {

// Transform the player's binary resources in memory. Throws std::runtime_error
// on unsupported menu layouts, language codes or conflicting identifiers.
std::string PrepareMenu(std::string_view original);
std::string PrepareLanguage(std::string_view original, std::string_view language);

std::string UpgradeMenu(std::string_view original);
std::string UpgradeLanguage(std::string_view original, std::string_view language);

}  // namespace n3::setup

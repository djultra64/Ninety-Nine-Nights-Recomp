#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace n3::recomp {

// The XLanguage ID of a language the game has text for: English 1, German 3,
// French 4, Spanish 5 or Italian 6. Nothing for any other value.
std::optional<std::uint32_t> SupportedGameLanguage(std::string_view id);

}  // namespace n3::recomp

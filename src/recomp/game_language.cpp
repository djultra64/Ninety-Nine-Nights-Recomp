#include "recomp/game_language.h"

#include <charconv>

namespace n3::recomp {

std::optional<std::uint32_t> SupportedGameLanguage(std::string_view id) {
  std::uint32_t value = 0;
  const auto end = id.data() + id.size();
  const auto [parsed_end, error] = std::from_chars(id.data(), end, value);
  if (error != std::errc{} || parsed_end != end) return std::nullopt;
  if (value != 1 && value != 3 && value != 4 && value != 5 && value != 6) return std::nullopt;
  return value;
}

}  // namespace n3::recomp

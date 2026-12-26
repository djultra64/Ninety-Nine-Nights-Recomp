#pragma once

#include <cstdint>
#include <istream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>

namespace n3::setup {
struct WrongInput : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct Extent {
  std::uint64_t offset;
  std::uint64_t size;
};

// Keys are slash-separated ASCII paths, sorted by bytes for the inventory check.
using Files = std::map<std::string, Extent>;
std::string Lower(std::string_view name);
void CheckName(std::string_view name);
Files ReadDisc(std::istream& input, std::uint64_t bytes);
}  // namespace n3::setup

// A small synthetic XDVDFS volume. No game data needed.
#include "setup/disc.h"

#include <cassert>
#include <sstream>
#include <string>

namespace {
using namespace n3::setup;
constexpr int kBlock = 2048;
constexpr int kDescriptor = 32 * kBlock;
constexpr int kRoot = 34 * kBlock;
constexpr int kData = 35 * kBlock;

void Put(std::string& s, int pos, unsigned n, int bytes = 4) {
  for (int i = 0; i != bytes; ++i) s.at(pos + i) = static_cast<char>(n >> (i * 8));
}

void Entry(std::string& s, int at, const std::string& name, unsigned sector, unsigned size,
           bool directory = false) {
  Put(s, at + 4, sector);
  Put(s, at + 8, size);
  s[at + 12] = directory ? 0x10 : 0x20;
  s[at + 13] = static_cast<char>(name.size());
  s.replace(at + 14, name.size(), name);
}

std::string Volume() {
  std::string s(38 * kBlock, '\0');
  for (int pos : {kDescriptor, kDescriptor + kBlock - 20})
    s.replace(pos, 20, "MICROSOFT*XBOX*MEDIA");
  Put(s, kDescriptor + 20, 34);
  Put(s, kDescriptor + 24, kBlock);
  Entry(s, kRoot, "default.xex", 36, 4);
  Put(s, kRoot, 8, 2);
  Put(s, kRoot + 2, 16, 2);
  Entry(s, kRoot + 32, "data", 35, kBlock, true);
  Entry(s, kRoot + 64, "$SystemUpdate", 0, 0, true);
  Entry(s, kData, "a (b).bin", 37, kBlock);
  return s;
}

void Reject(const std::string& s) {
  std::istringstream in(s);
  try {
    ReadDisc(in, s.size());
  } catch (const WrongInput&) {
    return;
  }
  assert(false && "Invalid disc accepted");
}
}  // namespace

int main() {
  auto s = Volume();
  std::istringstream in(s);
  auto files = ReadDisc(in, s.size());
  assert(files.size() == 2);
  assert(files.at("default.xex").offset == 36 * kBlock);
  assert(files.at("data/a (b).bin").size == kBlock);
  assert(files.at("data/a (b).bin").offset == 37 * kBlock);
  Reject("");
  Reject(s.substr(0, s.size() - 1));
  for (auto name : {"/abs", "..", ".", "x/y", "x\\y", "x:y", "x.", "x ", "COM1", "nul.txt"}) {
    auto bad = s;
    Entry(bad, kData, name, 37, kBlock);
    Reject(bad);
  }
  auto cycle = s;
  Put(cycle, kRoot + 32, 8, 2);
  Reject(cycle);
  auto nested = s;
  Entry(nested, kData, "sub", 35, kBlock, true);
  Reject(nested);
  auto truncated = s;
  Put(truncated, kDescriptor + 24, 13);
  Reject(truncated);
  auto alias = s;
  Entry(alias, kRoot + 64, "DEFAULT.XEX", 36, 4);
  Reject(alias);
  auto patch = s;
  Entry(patch, kRoot + 64, "default.xexp", 36, 4);
  Reject(patch);
  auto shifted = std::string(0x2080000, '\0') + s;
  std::istringstream large(shifted);
  assert(ReadDisc(large, shifted.size()).at("default.xex").offset == 0x2080000 + 36 * kBlock);
}

// The languages the game has text for.
#include "recomp/game_language.h"

#include <cstdio>

int main() {
  using n3::recomp::SupportedGameLanguage;
  int failures = 0;
  const auto check = [&failures](bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAILED: %s\n", what);
    ++failures;
  };
  for (const auto* id : {"1", "3", "4", "5", "6"})
    check(SupportedGameLanguage(id) == static_cast<unsigned>(id[0] - '0'), id);
  // Japanese, Korean, the host's own language and what is not a number.
  for (const auto* id : {"0", "2", "7", "99", "", "1x", " 1", "-1", "es"})
    check(!SupportedGameLanguage(id), id);
  return failures ? 1 : 0;
}

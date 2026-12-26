#include "settings/resolution_profile_lock.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <chrono>
#include <filesystem>
#ifndef _WIN32
#include <sys/stat.h>
#endif
namespace fs = std::filesystem;
int main() {
  const auto path=fs::temp_directory_path() / ("n3-lock-test-"+
    std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  assert(fs::create_directory(path));
  {
    n3::settings::ResolutionProfileLock first;
    n3::settings::ResolutionProfileLock second;
    assert(!first.held());
    assert(first.Acquire(path));
    assert(!first.Acquire(path));
    assert(!second.Acquire(path));
    // Another copy of the game has it: not a folder that cannot be written.
    assert(second.held());
    assert(!first.held());
  }
  {
    n3::settings::ResolutionProfileLock elsewhere;
    assert(!elsewhere.Acquire(path / "missing"));
    assert(!elsewhere.held());
  }
  {
    n3::settings::ResolutionProfileLock next;
    assert(next.Acquire(path));
  }
#ifndef _WIN32
  assert(fs::remove(path / "resolution.lock"));
  assert(mkfifo((path / "resolution.lock").c_str(), 0600) == 0);
  { n3::settings::ResolutionProfileLock fifo; assert(!fifo.Acquire(path)); }
  assert(fs::remove(path / "resolution.lock"));
  fs::create_symlink("missing-target", path / "resolution.lock");
  { n3::settings::ResolutionProfileLock symlink; assert(!symlink.Acquire(path)); }
#endif
  fs::remove_all(path);
}

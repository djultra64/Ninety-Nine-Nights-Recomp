#pragma once

#include <filesystem>
#include <string>

namespace rex::kernel {

template <class T>
struct Setting {
  T value;
  const T& Get() const { return value; }
};
struct TitlePaths {
  Setting<std::filesystem::path> game_root;
  Setting<std::filesystem::path> game_vfs_overlay;
  Setting<std::string> entry{"default.xex"};
};
struct TitleRuntime {
  TitlePaths paths;
  const TitlePaths& GetTitlePaths() const { return paths; }
};

}  // namespace rex::kernel

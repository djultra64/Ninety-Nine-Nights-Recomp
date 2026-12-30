#include "setup/import.h"
#include "setup/platform.h"

#include <cstdlib>
#include <iostream>
#include <string>

namespace n3::setup {
namespace fs = std::filesystem;
namespace {
std::string Variable(const char* name) {
#ifdef _WIN32
  char* value = nullptr;
  if (_dupenv_s(&value, nullptr, name) || !value) return {};
  std::string result(value);
  std::free(value);
  return result;
#else
  const auto* value = std::getenv(name);
  return value ? value : "";
#endif
}
fs::path Utf8(std::string_view text) {
  return fs::path(std::u8string(text.begin(), text.end()));
}
std::string Text(const fs::path& path) {
  const auto value = path.u8string();
  return {value.begin(), value.end()};
}

fs::path DataFolder(const fs::path& program) {
  const auto chosen = Variable("RECOMPLAUNCHER_DATA");
  if (!chosen.empty()) return fs::absolute(program / Utf8(chosen)).lexically_normal();
#ifndef _WIN32
  // The desktop AppImage is mounted read-only. The extracted launcher build
  // supplies RECOMPLAUNCHER_DATA, which always wins over this default.
  if (!Variable("APPIMAGE").empty() && !Variable("APPDIR").empty()) {
    auto home = Utf8(Variable("XDG_DATA_HOME"));
    if (!home.is_absolute()) home = Utf8(Variable("HOME")) / ".local/share";
    if (!home.is_absolute()) throw std::runtime_error("Set HOME to a writable absolute directory.");
    return home / "n3-recomp";
  }
#endif
  return program / "recompdata";
}

struct Status {
  bool visible = false;
  ~Status() { if (visible) EndProgress(); }
  void Report(double fraction, std::string_view text) const {
    std::cout << "progress " << fraction << " " << text << std::endl;
    if (visible) UpdateProgress(fraction, text);
  }
};
}  // namespace

int Run(const std::vector<std::string>& args) {
  bool prepare = false;
  const bool managed = Variable("RECOMPLAUNCHER") == "1";
  bool headless = managed || Variable("N3_NO_DIALOGS") == "1";
  auto error = [&](int code, const std::string& text) {
    std::cerr << text << std::endl;
    if (!headless) ShowError(text);
    return code;
  };
  try {
    fs::path input;
    std::vector<std::string> options;
    for (const auto& arg : args) {
      if (arg == "--prepare") {
        headless = prepare = true;
      } else if (arg.starts_with("--game=")) {
        input = Utf8(arg.substr(7));
      } else if (arg == "--keyboard") {
        options.emplace_back("--hid.mnk_mode=true");
      } else if (arg == "--windowed" || arg == "--fullscreen") {
        options.emplace_back(arg == "--windowed" ? "--no-fullscreen" : "--fullscreen");
      } else if (arg == "--help") {
        std::cout << "Ninety-Nine Nights Recomp\n"
                     "N3 [--prepare] [--game=PATH] [--keyboard] [--windowed | --fullscreen]\n"
                     "Use your Xbox 360 ISO or extracted folder. --prepare only imports the files.\n";
        return 0;
      } else {
        return error(2, "Unknown option. Run N3 --help for the supported options.");
      }
    }
    const auto program = ProgramDirectory();
    const auto data = DataFolder(program);
    if (prepare || !input.empty() || !IsReady(data)) {
      if (!prepare && input.empty() && !CanUpgrade(data)) {
        if (headless) return error(20, "Run Easy Setup or start N3 with --game=PATH.");
        input = ChooseCopy();
      }
      if (!input.empty() && Lower(Text(input.filename())) == "default.xex" && fs::is_regular_file(input))
        input = fs::absolute(input).parent_path();
      Status status;
      if (!headless) {
        BeginProgress();
        status.visible = true;
      }
      Prepare(data, input, [&](double f, std::string_view message) { status.Report(f, message); });
      if (prepare) return 0;
    }
    // The host verifies the executable again just before mounting it. These
    // arguments keep the player's backups independent from the GPU cache.
    options.emplace_back("--app.user_root=" + Text(data / "user"));
    options.emplace_back("--app.cache_root=" + Text(data / "cache/rexglue-0.15.0"));
    return Play(program / "runtime", data, options);
  } catch (const Cancelled&) {
    return 0;
  } catch (const WrongInput& e) {
    if (prepare) std::cout << "wrong-input game " << e.what() << std::endl;
    return error(20, e.what());
  } catch (const fs::filesystem_error& e) {
    return error(21, "Could not access the selected files or library. Check free space and permissions. " +
                     e.code().message());
  } catch (const std::exception& e) {
    return error(21, e.what());
  }
}
}  // namespace n3::setup

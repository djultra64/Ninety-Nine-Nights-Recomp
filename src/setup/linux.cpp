#include "setup/platform.h"

#include <SDL3/SDL.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <unistd.h>

namespace n3::setup {
namespace fs = std::filesystem;
namespace {
constexpr auto kTitle = "Ninety-Nine Nights Recomp";
SDL_Window* window = nullptr;
SDL_Renderer* renderer = nullptr;

struct Pick {
  std::atomic_bool done = false;
  std::string file;
  std::string error;
};

void SDLCALL Picked(void* context, const char* const* paths, int) {
  auto& pick = *static_cast<Pick*>(context);
  if (!paths)
    pick.error = SDL_GetError();
  else if (paths[0])
    pick.file = paths[0];
  pick.done.store(true);
}
}  // namespace

fs::path ProgramDirectory() {
  return fs::read_symlink("/proc/self/exe").parent_path();
}

fs::path ChooseCopy() {
  SDL_SetAppMetadata(kTitle, "0.1.0", "io.github.djultra64.N3Recomp");
  if (!SDL_Init(SDL_INIT_VIDEO))
    throw std::runtime_error("Cannot open the desktop file picker. Use --game=PATH.");
  constexpr SDL_DialogFileFilter filters[] = {
      {"Xbox 360 ISO or extracted default.xex", "iso;xex"}, {"All files", "*"}};
  Pick pick;
  SDL_ShowOpenFileDialog(Picked, &pick, nullptr, filters, 2, nullptr, false);
  while (!pick.done.load()) {
    SDL_PumpEvents();
    SDL_Delay(16);
  }
  if (!pick.error.empty())
    throw std::runtime_error("Cannot open the desktop file picker. Start with --game=PATH.\n" + pick.error);
  if (pick.file.empty()) throw Cancelled{};
  return pick.file;
}

void ShowError(const std::string& text) {
  SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, kTitle, text.c_str(), nullptr);
}

void BeginProgress() {
  // Only used during a standalone import. Easy Setup uses stdout.
  if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) return;
  SDL_SetHint(SDL_HINT_RENDER_DRIVER, "software");
  if (!SDL_CreateWindowAndRenderer(kTitle, 536, 110, SDL_WINDOW_HIGH_PIXEL_DENSITY, &window, &renderer))
    return;
  SDL_SetRenderLogicalPresentation(renderer, 536, 110, SDL_LOGICAL_PRESENTATION_LETTERBOX);
}

void UpdateProgress(double fraction, std::string_view text) {
  if (!window || !renderer) return;
  SDL_Event event;
  while (SDL_PollEvent(&event))
    if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
      throw Cancelled{};
  const int percent = static_cast<int>(fraction * 100 + 0.5);
  auto title = std::string(kTitle) + "  |  " + std::to_string(percent) + "%";
  SDL_SetWindowTitle(window, title.c_str());
  SDL_SetRenderDrawColor(renderer, 22, 21, 24, 255);
  SDL_RenderClear(renderer);
  SDL_SetRenderDrawColor(renderer, 253, 240, 209, 255);
  SDL_RenderDebugText(renderer, 24, 23, std::string(text).c_str());
  SDL_FRect bar{24, 48, 488, 7};
  SDL_SetRenderDrawColor(renderer, 71, 59, 58, 255);
  SDL_RenderFillRect(renderer, &bar);
  bar.w *= static_cast<float>(fraction);
  SDL_SetRenderDrawColor(renderer, 227, 164, 85, 255);
  SDL_RenderFillRect(renderer, &bar);
  SDL_SetRenderDrawColor(renderer, 203, 202, 204, 255);
  SDL_RenderDebugText(renderer, 24, 76, "Your original files will stay unchanged.");
  SDL_RenderPresent(renderer);
}

void EndProgress() {
  if (renderer) SDL_DestroyRenderer(renderer);
  if (window) SDL_DestroyWindow(window);
  SDL_Quit();
}

int Play(const fs::path& runtime, const fs::path& data, const std::vector<std::string>& options) {
  const auto program = runtime / "n3_recomp";
  if (setenv("RECOMPLAUNCHER_DATA", data.c_str(), 1))
    throw std::runtime_error("Could not select the game data folder.");
  fs::current_path(runtime);
  std::vector<char*> args{const_cast<char*>(program.c_str())};
  for (const auto& option : options) args.push_back(const_cast<char*>(option.c_str()));
  args.push_back(nullptr);
  execv(program.c_str(), args.data());
  throw std::runtime_error(std::string("Cannot start runtime/n3_recomp. Extract the whole archive. ") +
                           std::strerror(errno));
}
}  // namespace n3::setup

int main(int argc, char** argv) {
  return n3::setup::Run({argv + 1, argv + argc});
}

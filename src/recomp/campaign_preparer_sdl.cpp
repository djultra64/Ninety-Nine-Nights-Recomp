#include "recomp/campaign_preparer.h"

#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_timer.h>

namespace n3::recomp {

std::optional<int> RunSdlProcess(const std::vector<std::string>& arguments,
                                 const std::function<void(std::string_view)>& line,
                                 const std::function<bool()>& stopping) {
  std::vector<const char*> argv;
  for (const auto& argument : arguments) argv.push_back(argument.c_str());
  argv.push_back(nullptr);
  // A launcher's libraries are for the game, not for the system's Python.
  SDL_Environment* environment = SDL_CreateEnvironment(true);
  for (const char* name : {"LD_LIBRARY_PATH", "LD_PRELOAD"})
    SDL_UnsetEnvironmentVariable(environment, name);

  const SDL_PropertiesID options = SDL_CreateProperties();
  SDL_SetPointerProperty(options, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, argv.data());
  SDL_SetPointerProperty(options, SDL_PROP_PROCESS_CREATE_ENVIRONMENT_POINTER, environment);
  // run.py ends with its workers when this pipe closes, also if the game dies.
  SDL_SetNumberProperty(options, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_APP);
  SDL_SetNumberProperty(options, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
  SDL_SetBooleanProperty(options, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
  SDL_Process* process = SDL_CreateProcessWithProperties(options);
  SDL_DestroyProperties(options);
  SDL_DestroyEnvironment(environment);
  if (!process) return std::nullopt;

  SDL_IOStream* const output = SDL_GetProcessOutput(process);
  std::string pending;
  const auto read = [&] {
    char buffer[4096];
    while (const auto count = SDL_ReadIO(output, buffer, sizeof(buffer))) {
      pending.append(buffer, count);
      for (std::size_t end; (end = pending.find('\n')) != std::string::npos;) {
        std::string_view text(pending.data(), end);
        if (text.ends_with('\r')) text.remove_suffix(1);
        line(text);
        pending.erase(0, end + 1);
      }
    }
  };
  int code = -1;
  Uint64 stop_ns = 0;
  while (!SDL_WaitProcess(process, false, &code)) {
    read();
    if (!stop_ns && stopping()) {
      stop_ns = SDL_GetTicksNS();
      SDL_CloseIO(SDL_GetProcessInput(process));
    } else if (stop_ns && SDL_GetTicksNS() - stop_ns > SDL_SECONDS_TO_NS(3)) {
      SDL_KillProcess(process, true);
      SDL_WaitProcess(process, true, &code);
      break;
    }
    SDL_Delay(50);
  }
  read();
  SDL_DestroyProcess(process);
  return code;
}

}  // namespace n3::recomp

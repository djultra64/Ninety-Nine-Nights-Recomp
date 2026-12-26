#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include "setup/platform.h"

#include <iostream>
#include <stdexcept>

namespace n3::setup {
namespace fs = std::filesystem;
namespace {
constexpr auto kTitle = L"Ninety-Nine Nights Recomp";
Microsoft::WRL::ComPtr<IProgressDialog> progress;

std::wstring Wide(std::string_view s) {
  return fs::path(std::u8string(s.begin(), s.end())).wstring();
}
std::string Text(const fs::path& path) {
  auto s = path.u8string();
  return {s.begin(), s.end()};
}
}  // namespace

fs::path ProgramDirectory() {
  std::wstring path(32768, L'\0');
  DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  if (!n || n == path.size()) throw std::runtime_error("Cannot locate N3.exe.");
  path.resize(n);
  return fs::path(path).parent_path();
}

fs::path ChooseCopy() {
  std::wstring path(32768, L'\0');
  OPENFILENAMEW dialog{sizeof(OPENFILENAMEW)};
  dialog.lpstrTitle = L"Ninety-Nine Nights  |  Choose your Xbox 360 ISO or the extracted default.xex";
  dialog.lpstrFilter = L"Xbox 360 disc image or default.xex\0*.iso;default.xex\0\0";
  dialog.lpstrFile = path.data();
  dialog.nMaxFile = static_cast<DWORD>(path.size());
  dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER |
                 OFN_HIDEREADONLY | OFN_DONTADDTORECENT;
  if (!GetOpenFileNameW(&dialog)) {
    if (CommDlgExtendedError()) throw std::runtime_error("Could not open the file picker. Use --game=PATH.");
    throw Cancelled{};
  }
  return path.c_str();
}

void ShowError(const std::string& text) {
  MessageBoxW(nullptr, Wide(text).c_str(), kTitle, MB_OK | MB_ICONERROR);
}

void BeginProgress() {
  if (SUCCEEDED(CoCreateInstance(CLSID_ProgressDialog, nullptr, CLSCTX_INPROC_SERVER,
                                 IID_PPV_ARGS(&progress)))) {
    progress->SetTitle(kTitle);
    progress->SetLine(2, L"Your original files will stay unchanged.", FALSE, nullptr);
    progress->StartProgressDialog(nullptr, nullptr, PROGDLG_NORMAL | PROGDLG_AUTOTIME, nullptr);
  }
}

void UpdateProgress(double fraction, std::string_view text) {
  if (!progress) return;
  if (progress->HasUserCancelled()) throw Cancelled{};
  progress->SetLine(1, Wide(text).c_str(), FALSE, nullptr);
  progress->SetProgress64(static_cast<ULONGLONG>(fraction * 1000), 1000);
}

void EndProgress() {
  if (progress) progress->StopProgressDialog();
  progress.Reset();
}

int Play(const fs::path& runtime, const fs::path& data, const std::vector<std::string>& options) {
  if (!SetEnvironmentVariableW(L"RECOMPLAUNCHER_DATA", data.c_str()))
    throw std::runtime_error("Could not select the game data folder.");
  auto program = runtime / "n3_recomp.exe";
  // No shell. Only fixed switches and absolute paths ending in a file or folder
  // name, never a trailing separator. A quote is not a Windows path character.
  std::wstring command = L"\"" + program.wstring() + L"\"";
  for (const auto& arg : options) command += L" \"" + Wide(arg) + L"\"";
  STARTUPINFOW start{sizeof(STARTUPINFOW)};
  PROCESS_INFORMATION child{};
  if (!CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr,
                      runtime.c_str(), &start, &child))
    throw std::runtime_error("Could not start N3. Extract the full Windows ZIP and keep runtime beside N3.exe.");
  CloseHandle(child.hThread);
  DWORD code = 21;
  if (WaitForSingleObject(child.hProcess, INFINITE) == WAIT_OBJECT_0)
    GetExitCodeProcess(child.hProcess, &code);
  CloseHandle(child.hProcess);
  return static_cast<int>(code);
}

int Start() {
  int count = 0;
  auto argv = CommandLineToArgvW(GetCommandLineW(), &count);
  if (!argv) return 2;
  std::vector<std::string> args;
  for (int i = 1; i < count; ++i) args.push_back(Text(argv[i]));
  LocalFree(argv);
  return Run(args);
}
}  // namespace n3::setup

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  const auto result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  const int code = n3::setup::Start();
  if (SUCCEEDED(result)) CoUninitialize();
  return code;
}

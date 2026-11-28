#include <windows.h>

#include <cstdio>
#include <string>
#include <vector>

#include "transparent/windivert_api.h"

#ifndef UVSCOPE_VERSION
#define UVSCOPE_VERSION "0.0.0"
#endif

namespace {

using WinDivertOpenFn = HANDLE(WINAPI*)(const char*, int, short,
                                        unsigned long long);
using WinDivertCloseFn = BOOL(WINAPI*)(HANDLE);

constexpr int kLayerNetwork = 0;

void print_usage() {
  std::printf(
      "uvscope-transparent %s\n"
      "\n"
      "Windows transparent capture helper. The WinDivert driver is installed\n"
      "by the user, not bundled with uvscope.\n"
      "\n"
      "Usage:\n"
      "  uvscope-transparent --check-driver [--probe] [--windivert-dir DIR]\n"
      "  uvscope-transparent --version\n"
      "  uvscope-transparent --help\n"
      "\n"
      "  --check-driver     Locate WinDivert.dll and print its path/version.\n"
      "  --probe            Also open the WinDivert driver (needs administrator).\n"
      "  --windivert-dir    Directory containing WinDivert.dll (and its .sys).\n"
      "\n"
      "Download: https://github.com/basil00/WinDivert/releases (2.2.x, x64).\n",
      UVSCOPE_VERSION);
}

std::string narrow_utf8(const std::wstring& text) {
  if (text.empty()) return std::string();
  const int needed = WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                                         static_cast<int>(text.size()), nullptr,
                                         0, nullptr, nullptr);
  if (needed <= 0) return std::string();
  std::string out(static_cast<std::size_t>(needed), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.c_str(),
                      static_cast<int>(text.size()), &out[0], needed, nullptr,
                      nullptr);
  return out;
}

bool process_is_elevated() {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  TOKEN_ELEVATION elevation{};
  DWORD size = sizeof(elevation);
  const bool elevated =
      GetTokenInformation(token, TokenElevation, &elevation, size, &size) != 0 &&
      elevation.TokenIsElevated != 0;
  CloseHandle(token);
  return elevated;
}

std::string win_error_text(DWORD code) {
  LPWSTR buffer = nullptr;
  const DWORD size = FormatMessageW(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
      reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
  std::string message = "error " + std::to_string(code);
  if (size != 0 && buffer != nullptr) {
    std::wstring wide(buffer, size);
    while (!wide.empty() && (wide.back() == L'\r' || wide.back() == L'\n')) {
      wide.pop_back();
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                                           static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed > 0) {
      std::string utf8(static_cast<std::size_t>(needed), '\0');
      WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                          static_cast<int>(wide.size()), &utf8[0], needed,
                          nullptr, nullptr);
      message = utf8;
    }
  }
  if (buffer != nullptr) LocalFree(buffer);
  return message;
}

int check_driver(const std::wstring& windivert_dir, bool probe) {
  uvscope::transparent::WindivertLibrary library;
  std::vector<std::wstring> searched;
  std::string error;
  if (!uvscope::transparent::load_windivert(windivert_dir, &library, &searched,
                                            &error)) {
    std::fprintf(stderr, "windivert: %s\n", error.c_str());
    std::fprintf(stderr, "searched:\n");
    for (const auto& candidate : searched) {
      std::fprintf(stderr, "  %s\n", narrow_utf8(candidate).c_str());
    }
    std::fprintf(stderr,
                 "install WinDivert 2.2.x (x64) or pass --windivert-dir.\n"
                 "download: https://github.com/basil00/WinDivert/releases\n");
    return 2;
  }

  std::printf("windivert: found %s\n", narrow_utf8(library.path).c_str());
  if (!library.version.empty()) {
    std::printf("windivert: version %s\n", library.version.c_str());
  }
  if (!probe) {
    std::printf("windivert: dll ready (run with --probe as administrator to "
                "install/check the driver)\n");
    uvscope::transparent::unload_windivert(&library);
    return 0;
  }

  auto open = reinterpret_cast<WinDivertOpenFn>(
      GetProcAddress(library.module, "WinDivertOpen"));
  auto close = reinterpret_cast<WinDivertCloseFn>(
      GetProcAddress(library.module, "WinDivertClose"));
  if (open == nullptr || close == nullptr) {
    std::fprintf(stderr, "windivert: entry points are incomplete\n");
    uvscope::transparent::unload_windivert(&library);
    return 2;
  }
  // "false" matches nothing; opening still installs and starts the driver.
  HANDLE handle = open("false", kLayerNetwork, 0, 0);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD code = GetLastError();
    if (code == ERROR_ACCESS_DENIED && !process_is_elevated()) {
      std::fprintf(stderr,
                   "windivert: the driver is not available to this process; "
                   "run as administrator (first use installs the kernel "
                   "service).\n");
    } else if (code == ERROR_ACCESS_DENIED) {
      // The process is already elevated: on a first install the service can
      // be registered before the start wins, and the retry succeeds.
      std::fprintf(stderr,
                   "windivert: the WinDivert driver service failed to start "
                   "(access denied). Retry --probe, or start the WinDivert "
                   "service and try again.\n");
    } else if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ||
               code == ERROR_SERVICE_DOES_NOT_EXIST) {
      std::fprintf(stderr,
                   "windivert: the kernel driver is not installed yet; run as "
                   "administrator once to let WinDivert install it.\n");
    } else {
      std::fprintf(stderr, "windivert: cannot open the driver: %s\n",
                   win_error_text(code).c_str());
    }
    uvscope::transparent::unload_windivert(&library);
    return 3;
  }
  close(handle);
  std::printf("windivert: driver ready\n");
  uvscope::transparent::unload_windivert(&library);
  return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  bool check = false;
  bool probe = false;
  std::wstring windivert_dir;
  for (int i = 1; i < argc; ++i) {
    const std::wstring arg = argv[i];
    if (arg == L"--check-driver") {
      check = true;
    } else if (arg == L"--probe") {
      probe = true;
    } else if (arg == L"--windivert-dir") {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "--windivert-dir needs a directory\n");
        return 1;
      }
      windivert_dir = argv[++i];
    } else if (arg == L"--version") {
      std::printf("uvscope-transparent %s\n", UVSCOPE_VERSION);
      return 0;
    } else if (arg == L"--help" || arg == L"-h" || arg == L"/?") {
      print_usage();
      return 0;
    } else {
      std::fprintf(stderr, "unknown argument\n");
      print_usage();
      return 1;
    }
  }
  if (check) return check_driver(windivert_dir, probe);
  print_usage();
  return 1;
}

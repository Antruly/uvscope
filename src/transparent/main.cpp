#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "transparent/capture.h"
#include "transparent/flow_table.h"
#include "transparent/relay.h"
#include "transparent/windivert_api.h"

#ifndef UVSCOPE_VERSION
#define UVSCOPE_VERSION "0.0.0"
#endif

namespace {

using WinDivertOpenFn = HANDLE(WINAPI*)(const char*, int, short,
                                        unsigned long long);
using WinDivertCloseFn = BOOL(WINAPI*)(HANDLE);

std::atomic<bool> g_interrupted{false};

BOOL WINAPI console_handler(DWORD type) {
  if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT ||
      type == CTRL_CLOSE_EVENT) {
    g_interrupted.store(true);
    return TRUE;
  }
  return FALSE;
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
    message = narrow_utf8(wide);
  }
  if (buffer != nullptr) LocalFree(buffer);
  return message;
}

void print_usage() {
  std::printf(
      "uvscope-transparent %s\n"
      "\n"
      "Windows transparent capture helper. The WinDivert driver is installed\n"
      "by the user, not bundled with uvscope.\n"
      "\n"
      "Usage:\n"
      "  uvscope-transparent --check-driver [--probe] [--windivert-dir DIR]\n"
      "  uvscope-transparent --run --socks5 HOST:PORT [options]\n"
      "  uvscope-transparent --version\n"
      "\n"
      "  --check-driver     Locate WinDivert.dll and print its path/version.\n"
      "  --probe            Also open the WinDivert driver (needs administrator).\n"
      "  --run              Redirect outbound TCP to the local relay and tunnel\n"
      "                     every connection through uvscope's SOCKS5 server.\n"
      "  --socks5 H:P       uvscope's SOCKS5 endpoint (required with --run).\n"
      "  --socks5-user U    RFC 1929 username for that endpoint.\n"
      "  --socks5-pass P    RFC 1929 password.\n"
      "  --exclude-pid N    Never capture this pid (repeatable; uvscope's pid).\n"
      "  --exclude-image S  Never capture this image name (repeatable).\n"
      "  --windivert-dir D  Directory containing WinDivert.dll (and its .sys).\n"
      "\n"
      "Download: https://github.com/basil00/WinDivert/releases (2.2.x, x64).\n",
      UVSCOPE_VERSION);
}

struct Options {
  bool check_driver = false;
  bool probe = false;
  bool run = false;
  bool verbose = false;
  bool no_capture = false;
  std::wstring windivert_dir;
  std::string socks5_host;
  int socks5_port = 0;
  std::string socks5_user;
  std::string socks5_pass;
  std::set<std::uint32_t> exclude_pids;
  std::vector<std::wstring> exclude_images;
};

bool parse_socks5(const std::string& text, std::string* host, int* port) {
  const std::size_t colon = text.rfind(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= text.size()) {
    return false;
  }
  *host = text.substr(0, colon);
  *port = std::atoi(text.c_str() + colon + 1);
  return *port > 0 && *port <= 65535;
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

  if (library.open == nullptr || library.close == nullptr) {
    std::fprintf(stderr, "windivert: entry points are incomplete\n");
    uvscope::transparent::unload_windivert(&library);
    return 2;
  }
  // "false" matches nothing; opening still installs and starts the driver.
  HANDLE handle = library.open("false", WINDIVERT_LAYER_NETWORK, 0, 0);
  if (handle == INVALID_HANDLE_VALUE) {
    const DWORD code = GetLastError();
    if (code == ERROR_ACCESS_DENIED && !process_is_elevated()) {
      std::fprintf(stderr,
                   "windivert: the driver is not available to this process; "
                   "run as administrator (first use installs the kernel "
                   "service).\n");
    } else if (code == ERROR_ACCESS_DENIED) {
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
  library.close(handle);
  std::printf("windivert: driver ready\n");
  uvscope::transparent::unload_windivert(&library);
  return 0;
}

int run_transparent(const Options& options) {
  std::string probe_error;
  if (!uvscope::transparent::probe_socks5(
          options.socks5_host, options.socks5_port, options.socks5_user,
          options.socks5_pass, &probe_error)) {
    std::fprintf(stderr, "transparent: %s\n", probe_error.c_str());
    std::fprintf(stderr,
                 "refusing to redirect traffic without a working endpoint\n");
    return 5;
  }
  uvscope::transparent::FlowTable flows;
  uvscope::transparent::Relay relay(flows, options.socks5_host,
                                    options.socks5_port, options.socks5_user,
                                    options.socks5_pass);
  std::string error;
  if (!relay.start(&error)) {
    std::fprintf(stderr, "relay: %s\n", error.c_str());
    return 4;
  }
  uvscope::transparent::Capture capture(flows);
  if (options.no_capture) {
    std::printf("transparent: relay=127.0.0.1:%u (capture disabled)\n",
                relay.port());
    while (!g_interrupted.load()) {
      relay.poll_once();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    relay.stop();
    return 0;
  }
  uvscope::transparent::CaptureConfig config;
  config.relay_port = relay.port();
  config.exclude_pids = options.exclude_pids;
  config.exclude_pids.insert(GetCurrentProcessId());
  config.exclude_images = options.exclude_images;
  config.windivert_dir = options.windivert_dir;
  config.verbose = options.verbose;
  if (!capture.start(config, &error)) {
    std::fprintf(stderr, "capture: %s\n", error.c_str());
    return 3;
  }
  std::printf("transparent: probe ok, relay=127.0.0.1:%u socks5=%s:%d\n",
              relay.port(), options.socks5_host.c_str(), options.socks5_port);
  std::printf("transparent: forwarding; press Ctrl+C to stop\n");
  SetConsoleCtrlHandler(console_handler, TRUE);
  while (!g_interrupted.load()) {
    relay.poll_once();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  capture.stop();
  relay.stop();
  SetConsoleCtrlHandler(console_handler, FALSE);
  std::printf("transparent: stopped (%llu packets rewritten)\n",
              static_cast<unsigned long long>(capture.forwarded()));
  return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  // Unbuffered: the helper is usually started by a service/agent that reads
  // the log while it runs, and stdout to a pipe is otherwise block-buffered.
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  std::setvbuf(stderr, nullptr, _IONBF, 0);
  Options options;
  for (int i = 1; i < argc; ++i) {
    const std::wstring arg = argv[i];
    auto value = [&](std::wstring* out) -> bool {
      if (i + 1 >= argc) return false;
      *out = argv[++i];
      return true;
    };
    std::wstring text;
    if (arg == L"--check-driver") {
      options.check_driver = true;
    } else if (arg == L"--probe") {
      options.probe = true;
    } else if (arg == L"--run") {
      options.run = true;
    } else if (arg == L"--verbose") {
      options.verbose = true;
    } else if (arg == L"--no-capture") {
      options.no_capture = true;
    } else if (arg == L"--windivert-dir") {
      if (!value(&options.windivert_dir)) {
        std::fprintf(stderr, "--windivert-dir needs a directory\n");
        return 1;
      }
    } else if (arg == L"--socks5") {
      if (!value(&text) ||
          !parse_socks5(narrow_utf8(text), &options.socks5_host,
                        &options.socks5_port)) {
        std::fprintf(stderr, "--socks5 needs HOST:PORT\n");
        return 1;
      }
    } else if (arg == L"--socks5-user") {
      if (!value(&text)) return 1;
      options.socks5_user = narrow_utf8(text);
    } else if (arg == L"--socks5-pass") {
      if (!value(&text)) return 1;
      options.socks5_pass = narrow_utf8(text);
    } else if (arg == L"--exclude-pid") {
      if (!value(&text)) return 1;
      options.exclude_pids.insert(static_cast<std::uint32_t>(_wtoi(text.c_str())));
    } else if (arg == L"--exclude-image") {
      if (!value(&text)) return 1;
      options.exclude_images.push_back(text);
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
  if (options.check_driver) {
    return check_driver(options.windivert_dir, options.probe);
  }
  if (options.run) {
    if (options.socks5_host.empty() || options.socks5_port <= 0) {
      std::fprintf(stderr, "--run requires --socks5 HOST:PORT\n");
      return 1;
    }
    return run_transparent(options);
  }
  print_usage();
  return 1;
}

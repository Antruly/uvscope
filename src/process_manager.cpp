#include "process_manager.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#else
#include <dirent.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "util.h"

namespace uvscope {
namespace {

std::string iso_from_epoch(std::time_t value) {
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &value);
#else
  gmtime_r(&value, &tm);
#endif
  char buffer[32] = {0};
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buffer;
}

bool fail(std::string* error, std::string* code, const std::string& message,
          const std::string& kind) {
  if (error) *error = message;
  if (code) *code = kind;
  return false;
}

#ifdef _WIN32

std::string utf8(const std::wstring& value) {
  if (value.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, value.c_str(),
                                       static_cast<int>(value.size()), nullptr, 0,
                                       nullptr, nullptr);
  if (size <= 0) return {};
  std::string out(static_cast<std::size_t>(size), '\0');
  WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()),
                      out.data(), size, nullptr, nullptr);
  return out;
}

std::uint64_t filetime_ticks(const FILETIME& value) {
  ULARGE_INTEGER integer;
  integer.LowPart = value.dwLowDateTime;
  integer.HighPart = value.dwHighDateTime;
  return integer.QuadPart;
}

std::string filetime_iso(const FILETIME& value) {
  SYSTEMTIME utc{};
  if (!FileTimeToSystemTime(&value, &utc)) return {};
  char buffer[40] = {0};
  std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                utc.wYear, utc.wMonth, utc.wDay, utc.wHour, utc.wMinute,
                utc.wSecond);
  return buffer;
}

std::string process_user(HANDLE process) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return {};
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  if (size == 0) {
    CloseHandle(token);
    return {};
  }
  std::vector<unsigned char> buffer(size);
  if (!GetTokenInformation(token, TokenUser, buffer.data(), size, &size)) {
    CloseHandle(token);
    return {};
  }
  const auto* user = reinterpret_cast<const TOKEN_USER*>(buffer.data());
  char name[256] = {0};
  char domain[256] = {0};
  DWORD name_size = sizeof(name);
  DWORD domain_size = sizeof(domain);
  SID_NAME_USE use;
  std::string result;
  if (LookupAccountSidA(nullptr, user->User.Sid, name, &name_size, domain,
                        &domain_size, &use)) {
    result = name;
  }
  CloseHandle(token);
  return result;
}

#else

std::string read_proc_text(const std::string& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input) return {};
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

long clock_ticks() {
  static long value = 0;
  if (value <= 0) value = sysconf(_SC_CLK_TCK);
  if (value <= 0) value = 100;
  return value;
}

long page_bytes() {
  static long value = 0;
  if (value <= 0) value = sysconf(_SC_PAGESIZE);
  if (value <= 0) value = 4096;
  return value;
}

std::time_t boot_epoch() {
  static std::time_t cached = 0;
  if (cached != 0) return cached;
  std::istringstream input(read_proc_text("/proc/stat"));
  std::string line;
  while (std::getline(input, line)) {
    if (line.rfind("btime ", 0) == 0) {
      cached = static_cast<std::time_t>(std::strtoll(line.c_str() + 6, nullptr, 10));
      break;
    }
  }
  if (cached == 0) cached = std::time(nullptr);
  return cached;
}

bool parse_u64(const std::string& token, std::uint64_t* value) {
  if (token.empty()) return false;
  char* end = nullptr;
  errno = 0;
  const unsigned long long parsed = std::strtoull(token.c_str(), &end, 10);
  if (errno != 0 || end == token.c_str()) return false;
  *value = static_cast<std::uint64_t>(parsed);
  return true;
}

std::string user_name(uid_t uid) {
  char buffer[2048] = {0};
  passwd entry{};
  passwd* result = nullptr;
  if (getpwuid_r(uid, &entry, buffer, sizeof(buffer), &result) == 0 && result != nullptr) {
    return result->pw_name;
  }
  return std::to_string(static_cast<unsigned long long>(uid));
}

std::string state_label(char state) {
  switch (state) {
    case 'R': return "running";
    case 'S': return "sleeping";
    case 'D': return "disk";
    case 'Z': return "zombie";
    case 'T': return "stopped";
    case 't': return "tracing";
    case 'X': return "dead";
    case 'I': return "idle";
    default: return "other";
  }
}

std::uint64_t meminfo_bytes(const std::string& text, const std::string& key) {
  std::istringstream input(text);
  std::string line;
  while (std::getline(input, line)) {
    if (line.rfind(key, 0) != 0) continue;
    const auto colon = line.find(':');
    if (colon == std::string::npos) return 0;
    const auto value = std::strtoull(line.c_str() + colon + 1, nullptr, 10);
    return static_cast<std::uint64_t>(value) * 1024;
  }
  return 0;
}

#endif

}  // namespace

nlohmann::json ProcessManager::snapshot(std::string* error) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto now = std::chrono::steady_clock::now();
  nlohmann::json processes = nlohmann::json::array();
  nlohmann::json system = nlohmann::json::object();
  std::map<int, Sample> next;

#ifdef _WIN32

  SYSTEM_INFO info{};
  GetSystemInfo(&info);
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof(memory);
  GlobalMemoryStatusEx(&memory);
  char hostname[MAX_COMPUTERNAME_LENGTH + 1] = {0};
  DWORD hostname_size = sizeof(hostname);
  GetComputerNameA(hostname, &hostname_size);

  system = {{"platform", "windows"},
            {"hostname", hostname},
            {"cpuCount", static_cast<int>(info.dwNumberOfProcessors)},
            {"load", {0.0, 0.0, 0.0}},
            {"memoryTotal", memory.ullTotalPhys},
            {"memoryUsed", memory.ullTotalPhys - memory.ullAvailPhys},
            {"memoryAvailable", memory.ullAvailPhys},
            {"uptimeSeconds", GetTickCount64() / 1000},
            {"sampledAt", now_iso8601()}};

  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    if (error) *error = "could not enumerate processes";
    return system;
  }
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  int count = 0;
  if (Process32FirstW(snapshot, &entry)) {
    do {
      if (count++ >= 5000) break;
      const int pid = static_cast<int>(entry.th32ProcessID);
      const int ppid = static_cast<int>(entry.th32ParentProcessID);
      const std::string name = utf8(entry.szExeFile);
      double cpu = 0;
      std::uint64_t ticks = 0;
      std::uint64_t rss = 0;
      std::string user;
      std::string command;
      std::string started;
      HANDLE process = OpenProcess(
          PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE,
          static_cast<DWORD>(pid));
      if (process != nullptr) {
        FILETIME creation{}, exit{}, kernel{}, user_time{};
        if (GetProcessTimes(process, &creation, &exit, &kernel, &user_time)) {
          ticks = filetime_ticks(kernel) + filetime_ticks(user_time);
          started = filetime_iso(creation);
          const auto previous = previous_.find(pid);
          if (previous != previous_.end()) {
            const double elapsed =
                std::chrono::duration<double>(now - previous->second.at).count();
            if (elapsed > 0.001 && ticks >= previous->second.cpu_ticks) {
              cpu = static_cast<double>(ticks - previous->second.cpu_ticks) /
                    10000.0 / elapsed * 100.0;
            }
          }
        }
        PROCESS_MEMORY_COUNTERS_EX counters{};
        counters.cb = sizeof(counters);
        if (GetProcessMemoryInfo(process,
                                 reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                                 sizeof(counters))) {
          rss = counters.WorkingSetSize;
        }
        user = process_user(process);
        wchar_t path[1024] = {0};
        DWORD path_size = 1024;
        if (QueryFullProcessImageNameW(process, 0, path, &path_size)) {
          command = utf8(std::wstring(path, path_size));
        }
        CloseHandle(process);
      }
      next[pid] = {ticks, now};
      processes.push_back({{"pid", pid},
                           {"ppid", ppid},
                           {"name", name},
                           {"user", user},
                           {"state", "running"},
                           {"cpu", cpu},
                           {"memory", rss},
                           {"threads", static_cast<int>(entry.cntThreads)},
                           {"command", command},
                           {"startedAt", started}});
    } while (Process32NextW(snapshot, &entry));
  }
  CloseHandle(snapshot);
  system["processCount"] = count;
  previous_ = std::move(next);
  return {{"system", system}, {"processes", processes}};

#else

  const long hz = clock_ticks();
  const long page = page_bytes();
  const std::time_t boot = boot_epoch();

  const std::string meminfo = read_proc_text("/proc/meminfo");
  const std::uint64_t memory_total = meminfo_bytes(meminfo, "MemTotal:");
  std::uint64_t memory_available = meminfo_bytes(meminfo, "MemAvailable:");
  if (memory_available == 0) {
    memory_available = meminfo_bytes(meminfo, "MemFree:") +
                       meminfo_bytes(meminfo, "Buffers:") +
                       meminfo_bytes(meminfo, "Cached:");
  }
  std::vector<double> load{0.0, 0.0, 0.0};
  {
    std::istringstream input(read_proc_text("/proc/loadavg"));
    double one = 0, five = 0, fifteen = 0;
    if (input >> one >> five >> fifteen) load = {one, five, fifteen};
  }
  double uptime = 0;
  {
    std::istringstream input(read_proc_text("/proc/uptime"));
    input >> uptime;
  }
  char hostname[256] = {0};
  gethostname(hostname, sizeof(hostname) - 1);
  const long cpu_count = sysconf(_SC_NPROCESSORS_ONLN);

  system = {{"platform", "linux"},
            {"hostname", hostname},
            {"cpuCount", static_cast<int>(cpu_count > 0 ? cpu_count : 1)},
            {"load", load},
            {"memoryTotal", memory_total},
            {"memoryUsed", memory_total > memory_available
                               ? memory_total - memory_available
                               : 0},
            {"memoryAvailable", memory_available},
            {"uptimeSeconds", static_cast<std::uint64_t>(uptime)},
            {"sampledAt", now_iso8601()}};

  DIR* directory = opendir("/proc");
  if (directory == nullptr) {
    if (error) *error = "could not open /proc";
    return {{"system", system}, {"processes", processes}};
  }
  std::vector<int> pids;
  while (dirent* entry = readdir(directory)) {
    if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
    char* end = nullptr;
    const long pid = std::strtol(entry->d_name, &end, 10);
    if (end != entry->d_name && pid > 0) pids.push_back(static_cast<int>(pid));
  }
  closedir(directory);
  std::sort(pids.begin(), pids.end());

  int count = 0;
  for (const int pid : pids) {
    if (count >= 5000) break;
    const std::string base = "/proc/" + std::to_string(pid);
    const std::string stat_text = read_proc_text(base + "/stat");
    const auto open = stat_text.find('(');
    const auto close = stat_text.rfind(')');
    if (open == std::string::npos || close == std::string::npos ||
        close + 2 >= stat_text.size()) {
      continue;
    }
    const std::string name = stat_text.substr(open + 1, close - open - 1);
    std::istringstream fields(stat_text.substr(close + 2));
    std::vector<std::string> tokens;
    std::string token;
    while (fields >> token) tokens.push_back(token);
    if (tokens.size() < 22) continue;
    const char state = tokens[0].empty() ? '?' : tokens[0][0];
    const int ppid = static_cast<int>(std::strtol(tokens[1].c_str(), nullptr, 10));
    std::uint64_t utime = 0, stime = 0, start_time = 0, rss_pages = 0;
    if (!parse_u64(tokens[11], &utime) || !parse_u64(tokens[12], &stime) ||
        !parse_u64(tokens[19], &start_time) || !parse_u64(tokens[21], &rss_pages)) {
      continue;
    }
    const std::uint64_t ticks = utime + stime;
    const int threads = static_cast<int>(std::strtol(tokens[17].c_str(), nullptr, 10));
    const std::uint64_t rss = rss_pages * static_cast<std::uint64_t>(page);
    double cpu = 0;
    const auto previous = previous_.find(pid);
    if (previous != previous_.end()) {
      const double elapsed =
          std::chrono::duration<double>(now - previous->second.at).count();
      if (elapsed > 0.001 && ticks >= previous->second.cpu_ticks) {
        cpu = static_cast<double>(ticks - previous->second.cpu_ticks) /
              static_cast<double>(hz) / elapsed * 100.0;
      }
    }
    next[pid] = {ticks, now};

    struct stat directory_stat{};
    uid_t uid = 0;
    if (stat(base.c_str(), &directory_stat) == 0) uid = directory_stat.st_uid;
    std::string command = read_proc_text(base + "/cmdline");
    for (char& c : command) {
      if (c == '\0') c = ' ';
    }
    while (!command.empty() && command.back() == ' ') command.pop_back();
    if (command.size() > 512) command.resize(512);
    const std::time_t started = boot + static_cast<std::time_t>(start_time / hz);

    processes.push_back({{"pid", pid},
                         {"ppid", ppid},
                         {"name", name},
                         {"user", user_name(uid)},
                         {"state", state_label(state)},
                         {"stateCode", std::string(1, state)},
                         {"cpu", cpu},
                         {"memory", rss},
                         {"threads", threads},
                         {"command", command},
                         {"startedAt", iso_from_epoch(started)}});
    ++count;
  }
  system["processCount"] = count;
  previous_ = std::move(next);
  return {{"system", system}, {"processes", processes}};

#endif
}

bool ProcessManager::kill(int pid, bool force, std::string* error, std::string* code) {
#ifdef _WIN32
  if (pid <= 4 || pid == static_cast<int>(GetCurrentProcessId())) {
    return fail(error, code, "refusing to kill a protected process", "protected");
  }
  HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
  if (process == nullptr) {
    const DWORD error_code = GetLastError();
    if (error_code == ERROR_ACCESS_DENIED) {
      return fail(error, code, "permission denied", "forbidden");
    }
    if (error_code == ERROR_INVALID_PARAMETER) {
      return fail(error, code, "process not found", "not_found");
    }
    return fail(error, code, "could not open the process", "io_error");
  }
  const BOOL terminated = TerminateProcess(process, 1);
  CloseHandle(process);
  if (!terminated) {
    return fail(error, code, "could not terminate the process", "io_error");
  }
  return true;
#else
  if (pid <= 1 || pid == static_cast<int>(getpid())) {
    return fail(error, code, "refusing to kill a protected process", "protected");
  }
  const int signal_number = force ? SIGKILL : SIGTERM;
  if (::kill(static_cast<pid_t>(pid), signal_number) != 0) {
    if (errno == ESRCH) return fail(error, code, "process not found", "not_found");
    if (errno == EPERM) return fail(error, code, "permission denied", "forbidden");
    return fail(error, code, std::string("kill failed: ") + std::strerror(errno),
                "io_error");
  }
  return true;
#endif
}

}  // namespace uvscope

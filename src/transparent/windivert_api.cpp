#include "transparent/windivert_api.h"

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

namespace uvscope {
namespace transparent {
namespace {

const char* const kRequiredSymbols[] = {
    "WinDivertOpen", "WinDivertRecv", "WinDivertSend", "WinDivertClose",
    "WinDivertHelperCalcChecksums",
};

std::wstring executable_directory() {
  std::wstring buffer(MAX_PATH, L'\0');
  for (;;) {
    const DWORD size = GetModuleFileNameW(nullptr, &buffer[0],
                                          static_cast<DWORD>(buffer.size()));
    if (size == 0) return std::wstring();
    if (size < buffer.size() - 1) {
      buffer.resize(size);
      break;
    }
    buffer.resize(buffer.size() * 2);
  }
  return std::filesystem::path(buffer).parent_path().wstring();
}

std::wstring environment_value(const wchar_t* name) {
  const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
  if (size == 0) return std::wstring();
  std::wstring value(size, L'\0');
  const DWORD written = GetEnvironmentVariableW(name, &value[0], size);
  if (written == 0 || written >= size) return std::wstring();
  value.resize(written);
  return value;
}

void add_candidate(std::vector<std::wstring>* out,
                   const std::filesystem::path& directory) {
  if (directory.empty()) return;
  const std::wstring candidate =
      (directory / L"WinDivert.dll").wstring();
  for (const auto& existing : *out) {
    if (_wcsicmp(existing.c_str(), candidate.c_str()) == 0) return;
  }
  out->push_back(candidate);
}

}  // namespace

std::vector<std::wstring> windivert_candidates(const std::wstring& explicit_dir) {
  std::vector<std::wstring> out;
  if (!explicit_dir.empty()) {
    std::filesystem::path given(explicit_dir);
    if (given.filename().wstring() == L"WinDivert.dll") {
      out.push_back(given.wstring());
    } else {
      add_candidate(&out, given);
    }
  }
  add_candidate(&out, std::filesystem::path(executable_directory()));
  for (const wchar_t* name : {L"ProgramW6432", L"ProgramFiles", L"ProgramFiles(x86)"}) {
    const std::wstring base = environment_value(name);
    if (!base.empty()) add_candidate(&out, std::filesystem::path(base) / L"WinDivert");
  }
  const std::wstring path_env = environment_value(L"PATH");
  std::size_t start = 0;
  while (start <= path_env.size()) {
    const std::size_t end = path_env.find(L';', start);
    const std::wstring entry =
        path_env.substr(start, end == std::wstring::npos ? std::wstring::npos
                                                          : end - start);
    if (!entry.empty()) add_candidate(&out, std::filesystem::path(entry));
    if (end == std::wstring::npos) break;
    start = end + 1;
  }
  return out;
}

bool windivert_file_version(const std::wstring& path, std::string* version) {
  DWORD ignored = 0;
  const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
  if (size == 0) return false;
  std::vector<unsigned char> data(size);
  if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return false;
  // Explorer shows the string value ("2.2"); prefer it over the fixed file
  // info, which encodes the same driver as 2.0.0.0.
  struct Translation {
    WORD language;
    WORD code_page;
  };
  Translation* translations = nullptr;
  UINT translation_bytes = 0;
  if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation",
                     reinterpret_cast<void**>(&translations),
                     &translation_bytes) &&
      translations != nullptr && translation_bytes >= sizeof(Translation)) {
    wchar_t key[128];
    _snwprintf_s(key, 128, _TRUNCATE,
                 L"\\StringFileInfo\\%04x%04x\\ProductVersion",
                 translations[0].language, translations[0].code_page);
    wchar_t* text = nullptr;
    UINT text_bytes = 0;
    if (VerQueryValueW(data.data(), key, reinterpret_cast<void**>(&text),
                       &text_bytes) &&
        text != nullptr && text_bytes > 1) {
      const int needed = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0,
                                             nullptr, nullptr);
      if (needed > 1) {
        std::string utf8(static_cast<std::size_t>(needed - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text, -1, &utf8[0], needed, nullptr,
                            nullptr);
        *version = utf8;
        return true;
      }
    }
  }
  VS_FIXEDFILEINFO* info = nullptr;
  UINT length = 0;
  if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info),
                      &length) ||
      info == nullptr || length < sizeof(VS_FIXEDFILEINFO)) {
    return false;
  }
  *version = std::to_string(HIWORD(info->dwFileVersionMS)) + "." +
             std::to_string(LOWORD(info->dwFileVersionMS)) + "." +
             std::to_string(HIWORD(info->dwFileVersionLS)) + "." +
             std::to_string(LOWORD(info->dwFileVersionLS));
  // The MSYS2 build of WinDivert reports 2.2.2.0; keep the conventional
  // three-component spelling when the fourth one is zero.
  if (version->size() > 2 && version->compare(version->size() - 2, 2, ".0") == 0) {
    version->resize(version->size() - 2);
  }
  return true;
}

bool load_windivert(const std::wstring& explicit_dir, WindivertLibrary* out,
                    std::vector<std::wstring>* searched, std::string* error) {
  if (out == nullptr) return false;
  const std::vector<std::wstring> candidates = windivert_candidates(explicit_dir);
  if (searched != nullptr) *searched = candidates;

  std::string last_error = "WinDivert.dll was not found";
  for (const auto& candidate : candidates) {
    const DWORD attributes = GetFileAttributesW(candidate.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
      continue;
    }
    HMODULE module = LoadLibraryExW(candidate.c_str(), nullptr,
                                    LOAD_WITH_ALTERED_SEARCH_PATH);
    if (module == nullptr) {
      last_error = "Cannot load " +
                   std::filesystem::path(candidate).string() + " (error " +
                   std::to_string(GetLastError()) + ")";
      continue;
    }
    bool complete = true;
    for (const char* symbol : kRequiredSymbols) {
      if (GetProcAddress(module, symbol) == nullptr) {
        complete = false;
        break;
      }
    }
    if (!complete) {
      FreeLibrary(module);
      last_error = std::filesystem::path(candidate).string() +
                   " is not a WinDivert 2.x library";
      continue;
    }
    out->module = module;
    out->open = reinterpret_cast<decltype(out->open)>(
        GetProcAddress(module, "WinDivertOpen"));
    out->recv = reinterpret_cast<decltype(out->recv)>(
        GetProcAddress(module, "WinDivertRecv"));
    out->send = reinterpret_cast<decltype(out->send)>(
        GetProcAddress(module, "WinDivertSend"));
    out->close = reinterpret_cast<decltype(out->close)>(
        GetProcAddress(module, "WinDivertClose"));
    out->calc_checksums = reinterpret_cast<decltype(out->calc_checksums)>(
        GetProcAddress(module, "WinDivertHelperCalcChecksums"));
    out->path = candidate;
    out->version.clear();
    // WinDivert.dll carries no VERSIONINFO; the .sys beside it does ("2.2").
    windivert_file_version(candidate, &out->version);
    if (out->version.empty()) {
      const std::filesystem::path directory =
          std::filesystem::path(candidate).parent_path();
      for (const wchar_t* driver : {L"WinDivert64.sys", L"WinDivert32.sys"}) {
        if (windivert_file_version((directory / driver).wstring(),
                                   &out->version)) {
          break;
        }
      }
    }
    return true;
  }
  if (error != nullptr) *error = last_error;
  return false;
}

void unload_windivert(WindivertLibrary* library) {
  if (library == nullptr || library->module == nullptr) return;
  FreeLibrary(library->module);
  library->module = nullptr;
}

}  // namespace transparent
}  // namespace uvscope

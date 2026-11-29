#pragma once

#if defined(_WIN32)

#include <windows.h>

#include <string>
#include <vector>

#include "windivert.h"

// windivert.h defines the SAL placeholders away for non-MSVC compilers
// (__in, __out, ...); libstdc++ uses __out as a parameter name in
// <bits/stl_algo.h>, so they must not leak into the standard headers.
#undef __in
#undef __in_opt
#undef __out
#undef __out_opt
#undef __inout
#undef __inout_opt

namespace uvscope {
namespace transparent {

// The WinDivert user-mode DLL is installed by the user, never bundled with
// uvscope. This loader looks for it in the places a person would actually put
// it and reports the absolute path of whatever it found.
struct WindivertLibrary {
  HMODULE module = nullptr;
  std::wstring path;
  std::string version;

  // Resolved entry points (WinDivert is loaded dynamically, never linked).
  decltype(&::WinDivertOpen) open = nullptr;
  decltype(&::WinDivertRecv) recv = nullptr;
  decltype(&::WinDivertSend) send = nullptr;
  decltype(&::WinDivertClose) close = nullptr;
  decltype(&::WinDivertHelperCalcChecksums) calc_checksums = nullptr;

  bool loaded() const { return module != nullptr; }
};

// Candidate DLL locations in the order they are tried. `explicit_dir` comes
// from --windivert-dir and may be empty.
std::vector<std::wstring> windivert_candidates(const std::wstring& explicit_dir);

// Loads the DLL (not the driver) and resolves the entry points M1 needs.
// Returns false with `error` set when nothing usable was found; `searched`
// always receives the full list, so the caller can print it.
bool load_windivert(const std::wstring& explicit_dir, WindivertLibrary* out,
                    std::vector<std::wstring>* searched, std::string* error);

// Reads the fixed file version ("2.2.2"). False when the resource is absent.
bool windivert_file_version(const std::wstring& path, std::string* version);

void unload_windivert(WindivertLibrary* library);

}  // namespace transparent
}  // namespace uvscope

#endif  // _WIN32

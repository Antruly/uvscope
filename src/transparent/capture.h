#pragma once

#if defined(_WIN32)

#include <atomic>
#include <cstdint>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "transparent/flow_table.h"
#include "transparent/windivert_api.h"

namespace uvscope {
namespace transparent {

struct CaptureConfig {
  std::uint16_t relay_port = 0;
  // Processes whose connections must never be captured: uvscope itself (its
  // outbound would otherwise loop back into the relay) and any extra pid.
  std::set<std::uint32_t> exclude_pids;
  // Image basenames to exclude as well, for "exclude uvscope.exe" without
  // knowing its pid up front.
  std::vector<std::wstring> exclude_images;
  // Optional --windivert-dir; empty means the default search list.
  std::wstring windivert_dir;
  // --verbose: one line per classified SYN (pid, target, decision).
  bool verbose = false;
};

// Owns the WinDivert handle and its blocking receive thread. Rewrites the
// destination of selected outbound connections to the local relay (keeping the
// application's source port) and rewrites the relay's replies back to the
// original destination, so the application's TCP stack never notices.
class Capture {
 public:
  explicit Capture(FlowTable& flows);
  ~Capture();

  Capture(const Capture&) = delete;
  Capture& operator=(const Capture&) = delete;

  bool start(const CaptureConfig& config, std::string* error);
  void stop();
  std::uint64_t forwarded() const { return forwarded_.load(); }

 private:
  void run();
  void process(unsigned char* packet, UINT length, WINDIVERT_ADDRESS& address);
  void reinject(unsigned char* packet, UINT length, WINDIVERT_ADDRESS& address);
  bool excluded(std::uint32_t pid) const;
  static std::uint32_t tcp_owner_pid(const WINDIVERT_IPHDR& ip,
                                     const WINDIVERT_TCPHDR& tcp);

  FlowTable& flows_;
  CaptureConfig config_;
  WindivertLibrary api_;
  HANDLE handle_ = INVALID_HANDLE_VALUE;
  std::thread thread_;
  std::atomic<bool> stopping_{false};
  std::atomic<std::uint64_t> forwarded_{0};
};

}  // namespace transparent
}  // namespace uvscope

#endif  // _WIN32

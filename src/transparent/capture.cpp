#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>

#include "transparent/capture.h"

#include <chrono>
#include <cstdio>
#include <cstring>

namespace uvscope {
namespace transparent {
namespace {

std::uint16_t fold_checksum(std::uint32_t sum) {
  while (sum >> 16) sum = (sum & 0xffffu) + (sum >> 16);
  return static_cast<std::uint16_t>(~sum);
}

// Recomputes the IPv4 header and TCP checksums in place. WinDivert's helper
// exists too, but computing them here keeps the rewrite identical to what the
// rest of the packet expects (and is what the reference implementation does).
void recalc_checksums(unsigned char* packet, UINT length) {
  auto* ip = reinterpret_cast<WINDIVERT_IPHDR*>(packet);
  if (length < sizeof(WINDIVERT_IPHDR) || ip->Version != 4) return;
  const std::size_t ip_header = static_cast<std::size_t>(ip->HdrLength) * 4;
  if (ip_header < sizeof(WINDIVERT_IPHDR) || ip_header + sizeof(WINDIVERT_TCPHDR) > length) {
    return;
  }
  auto* tcp = reinterpret_cast<WINDIVERT_TCPHDR*>(packet + ip_header);
  const std::size_t tcp_length = length - ip_header;

  ip->Checksum = 0;
  std::uint32_t sum = 0;
  for (std::size_t i = 0; i < ip_header; i += 2) {
    sum += (static_cast<std::uint32_t>(packet[i]) << 8) | packet[i + 1];
  }
  ip->Checksum = htons(fold_checksum(sum));

  tcp->Checksum = 0;
  sum = 0;
  const auto* source = reinterpret_cast<const unsigned char*>(&ip->SrcAddr);
  const auto* destination = reinterpret_cast<const unsigned char*>(&ip->DstAddr);
  const auto add = [&sum](unsigned char high, unsigned char low) {
    sum += (static_cast<std::uint32_t>(high) << 8) | low;
  };
  add(source[0], source[1]);
  add(source[2], source[3]);
  add(destination[0], destination[1]);
  add(destination[2], destination[3]);
  add(0, IPPROTO_TCP);
  add(static_cast<unsigned char>((tcp_length >> 8) & 0xff),
      static_cast<unsigned char>(tcp_length & 0xff));
  auto* tcp_bytes = reinterpret_cast<unsigned char*>(tcp);
  for (std::size_t i = 0; i + 1 < tcp_length; i += 2) {
    add(tcp_bytes[i], tcp_bytes[i + 1]);
  }
  if ((tcp_length & 1) != 0) add(tcp_bytes[tcp_length - 1], 0);
  tcp->Checksum = htons(fold_checksum(sum));
}

// The interface Windows would use to reach `address` (network order). Injected
// inbound packets carry an interface index; using the original outbound
// packet's physical index for a loopback destination makes WFP drop them.
DWORD interface_index_for(std::uint32_t address) {
  sockaddr_in target{};
  target.sin_family = AF_INET;
  target.sin_addr.s_addr = address;
  DWORD index = 0;
  if (GetBestInterfaceEx(reinterpret_cast<sockaddr*>(&target), &index) !=
      NO_ERROR) {
    return 1;  // loopback
  }
  return index;
}

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::wstring image_basename(std::uint32_t pid) {
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr) return std::wstring();
  wchar_t path[MAX_PATH * 2];
  DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
  std::wstring name;
  if (QueryFullProcessImageNameW(process, 0, path, &size) && size > 0) {
    std::wstring full(path, size);
    const std::size_t slash = full.find_last_of(L"\\/");
    name = slash == std::wstring::npos ? full : full.substr(slash + 1);
  }
  CloseHandle(process);
  return name;
}

}  // namespace

Capture::Capture(FlowTable& flows) : flows_(flows) {}

Capture::~Capture() {
  stop();
  unload_windivert(&api_);
}

bool Capture::start(const CaptureConfig& config, std::string* error) {
  config_ = config;
  std::vector<std::wstring> searched;
  std::string load_error;
  if (!load_windivert(config_.windivert_dir, &api_, &searched, &load_error)) {
    if (error) *error = load_error;
    return false;
  }
  char filter[512];
  std::snprintf(
      filter, sizeof(filter),
      "ip and tcp and not impostor and ((outbound and not loopback) or "
      "(loopback and (tcp.SrcPort == %u or tcp.DstPort == %u)))",
      static_cast<unsigned>(config_.relay_port),
      static_cast<unsigned>(config_.relay_port));
  handle_ = api_.open(filter, WINDIVERT_LAYER_NETWORK, -100, 0);
  if (handle_ == INVALID_HANDLE_VALUE) {
    if (error) {
      *error = "WinDivertOpen failed (error " +
               std::to_string(GetLastError()) + ")";
    }
    return false;
  }
  stopping_.store(false);
  thread_ = std::thread([this] { run(); });
  return true;
}

void Capture::stop() {
  stopping_.store(true);
  if (handle_ != INVALID_HANDLE_VALUE && api_.close != nullptr) {
    api_.close(handle_);
    handle_ = INVALID_HANDLE_VALUE;
  }
  if (thread_.joinable()) thread_.join();
}

bool Capture::excluded(std::uint32_t pid) const {
  if (pid == 0) return true;
  if (pid == GetCurrentProcessId()) return true;
  if (config_.exclude_pids.count(pid) != 0) return true;
  if (config_.exclude_images.empty()) return false;
  const std::wstring name = image_basename(pid);
  if (name.empty()) return false;
  for (const auto& wanted : config_.exclude_images) {
    if (_wcsicmp(name.c_str(), wanted.c_str()) == 0) return true;
  }
  return false;
}

std::uint32_t Capture::tcp_owner_pid(const WINDIVERT_IPHDR& ip,
                                     const WINDIVERT_TCPHDR& tcp) {
  DWORD size = 0;
  if (GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET,
                          TCP_TABLE_OWNER_PID_ALL, 0) !=
          ERROR_INSUFFICIENT_BUFFER &&
      size == 0) {
    return 0;
  }
  std::vector<char> buffer(size);
  if (GetExtendedTcpTable(buffer.data(), &size, FALSE, AF_INET,
                          TCP_TABLE_OWNER_PID_ALL, 0) != NO_ERROR) {
    return 0;
  }
  const auto* table =
      reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buffer.data());
  // Both the table and the packet keep addresses/ports in network order.
  for (DWORD i = 0; i < table->dwNumEntries; ++i) {
    const auto& row = table->table[i];
    if (row.dwState == MIB_TCP_STATE_LISTEN) continue;
    if (row.dwLocalAddr != ip.SrcAddr) continue;
    if (static_cast<u_short>(row.dwLocalPort) != tcp.SrcPort) continue;
    return row.dwOwningPid;
  }
  return 0;
}

void Capture::reinject(unsigned char* packet, UINT length,
                       WINDIVERT_ADDRESS& address) {
  if (api_.send == nullptr) return;
  UINT sent = length;
  if (!api_.send(handle_, packet, length, &sent, &address)) {
    const DWORD code = GetLastError();
    if (code != ERROR_NO_DATA) {
      std::fprintf(stderr, "send failed: %lu (outbound=%u loopback=%u)\n",
                   static_cast<unsigned long>(code), address.Outbound,
                   address.Loopback);
    }
  }
}

void Capture::process(unsigned char* packet, UINT length,
                      WINDIVERT_ADDRESS& address) {
  auto* ip = reinterpret_cast<WINDIVERT_IPHDR*>(packet);
  if (length < sizeof(WINDIVERT_IPHDR) || ip->Version != 4 ||
      ip->Protocol != IPPROTO_TCP || ip->HdrLength < 5) {
    reinject(packet, length, address);
    return;
  }
  const std::size_t tcp_offset = static_cast<std::size_t>(ip->HdrLength) * 4;
  if (tcp_offset + sizeof(WINDIVERT_TCPHDR) > length) {
    reinject(packet, length, address);
    return;
  }
  auto* tcp = reinterpret_cast<WINDIVERT_TCPHDR*>(packet + tcp_offset);
  const std::uint16_t src_port = ntohs(tcp->SrcPort);
  const std::uint16_t dst_port = ntohs(tcp->DstPort);

  if (address.Outbound) {
    if (config_.relay_port == 0) {
      reinject(packet, length, address);
      return;
    }
    if (tcp->Syn && !tcp->Ack) {
      const std::uint32_t pid = tcp_owner_pid(*ip, *tcp);
      if (config_.verbose) {
        const unsigned char* s = reinterpret_cast<const unsigned char*>(&ip->SrcAddr);
        const unsigned char* d = reinterpret_cast<const unsigned char*>(&ip->DstAddr);
        std::fprintf(stderr,
                     "syn %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u pid=%lu %s\n",
                     s[0], s[1], s[2], s[3], src_port, d[0], d[1], d[2], d[3],
                     dst_port, static_cast<unsigned long>(pid),
                     excluded(pid) ? "passthrough" : "redirect");
      }
      if (excluded(pid)) {
        reinject(packet, length, address);
        return;
      }
      Flow flow;
      std::memcpy(flow.dst, &ip->DstAddr, 4);
      flow.port = dst_port;
      flow.created_ms = now_ms();
      flows_.add(src_port, flow);
      flows_.sweep(flow.created_ms, 120000, 8192);
    }
    Flow flow;
    if (!flows_.find(src_port, &flow) ||
        std::memcmp(flow.dst, &ip->DstAddr, 4) != 0 ||
        flow.port != dst_port) {
      reinject(packet, length, address);
      return;
    }
    // Forward: destination becomes loopback and the relay port; the source
    // address/port are preserved so the relay sees the application.
    ip->DstAddr = ip->SrcAddr;
    tcp->DstPort = htons(config_.relay_port);
    address.Outbound = 1;   // send it; the loopback path delivers to the relay
    address.Loopback = 1;
    address.Impostor = 1;   // never re-captured by our own filter
    address.Network.IfIdx = interface_index_for(ip->DstAddr);
    address.Network.SubIfIdx = 0;
    // Let the driver recalculate the checksums: a set flag tells it to trust
    // the packet's existing value, which is exactly what a rewrite invalidates.
    address.IPChecksum = 0;
    address.TCPChecksum = 0;
    recalc_checksums(packet, length);
    forwarded_.fetch_add(1);
    reinject(packet, length, address);
    return;
  }

  if (address.Loopback && src_port == config_.relay_port) {
    Flow flow;
    if (!flows_.find(dst_port, &flow)) {
      reinject(packet, length, address);
      return;
    }
    // Reverse: the reply must look like it came from the real destination.
    std::memcpy(&ip->SrcAddr, flow.dst, 4);
    tcp->SrcPort = htons(flow.port);
    address.Outbound = 0;
    address.Loopback = 0;
    address.Network.IfIdx = interface_index_for(ip->DstAddr);
    address.Network.SubIfIdx = 0;
    address.IPChecksum = 0;
    address.TCPChecksum = 0;
    recalc_checksums(packet, length);
    reinject(packet, length, address);
    return;
  }

  reinject(packet, length, address);
}

void Capture::run() {
  std::vector<unsigned char> packet(65535);
  const UINT capacity = static_cast<UINT>(packet.size());
  while (!stopping_.load()) {
    WINDIVERT_ADDRESS address{};
    UINT received = 0;
    // Always offer the full buffer: reusing the previous packet's length as
    // the capacity silently truncates every later, larger packet.
    if (!api_.recv(handle_, packet.data(), capacity, &received, &address)) {
      const DWORD code = GetLastError();
      if (code == ERROR_NO_DATA || code == ERROR_OPERATION_ABORTED ||
          code == ERROR_INVALID_HANDLE) {
        break;
      }
      continue;
    }
    process(packet.data(), received, address);
  }
}

}  // namespace transparent
}  // namespace uvscope

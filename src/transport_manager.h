#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "socks5_proxy.h"
#include "store.h"

namespace uvscope {

// Long-lived transport sessions. The manager owns one libuv loop on its own
// thread; web handlers only enqueue commands and read snapshots, so a slow or
// stalled target can never block the control plane.
class TransportManager {
 public:
  explicit TransportManager(std::string executable_path = "",
                            std::filesystem::path certs_dir = {});
  ~TransportManager();

  TransportManager(const TransportManager&) = delete;
  TransportManager& operator=(const TransportManager&) = delete;

  bool available() const;
  const std::string& start_error() const;

  // All methods are thread-safe. `create_tcp_session` returns immediately with
  // state "connecting"; callers poll `tcp_session_events` for progress.
  nlohmann::json create_tcp_session(const std::string& host, int port,
                                    int connect_timeout_ms,
                                    const Socks5Proxy& proxy,
                                    std::string* error);
  nlohmann::json tcp_sessions() const;
  nlohmann::json tcp_session(const std::string& id) const;
  nlohmann::json tcp_session_events(const std::string& id, std::uint64_t after,
                                    int limit) const;
  bool tcp_send(const std::string& id, const std::string& payload,
                const std::string& encoding, std::string* error);
  bool tcp_close(const std::string& id, std::string* error);

  // TCP/UDP listeners. Configs are persisted by Store; the manager owns the
  // runtime and exposes snapshots/events for the UI.
  bool add_listener(const ListenerConfig& config, std::string* error);
  bool start_listener(const std::string& id, std::string* error);
  bool stop_listener(const std::string& id, std::string* error);
  bool remove_listener(const std::string& id, std::string* error);
  // Cheap thread-safe liveness check used by the desired-state supervisor.
  bool listener_running(const std::string& id) const;
  nlohmann::json listeners() const;
  nlohmann::json listener(const std::string& id) const;
  nlohmann::json listener_events(const std::string& id, std::uint64_t after,
                                 int limit) const;
  nlohmann::json listener_sessions(const std::string& id) const;
  nlohmann::json listener_session_events(const std::string& id,
                                         const std::string& session_id,
                                         std::uint64_t after, int limit) const;
  bool listener_send(const std::string& id, const std::string& session_id,
                     const std::string& peer_host, int peer_port,
                     const std::string& payload, const std::string& encoding,
                     std::string* error);
  bool listener_close_session(const std::string& id,
                              const std::string& session_id,
                              std::string* error);
  nlohmann::json listener_traffic(const std::string& id, std::uint64_t after,
                                  int limit) const;
  bool listener_clear_traffic(const std::string& id, std::string* error);
  // Registers a process-wide listener traffic stream. The sink may be invoked
  // from any thread (transport loop or isolated child IPC thread) and must be
  // thread-safe and non-blocking; messages are
  // {"type":"traffic","event":{...}} and {"type":"cleared"}.
  void set_traffic_sink(
      std::function<void(const std::string& listener_id,
                         const nlohmann::json& message)> sink);
  nlohmann::json listener_captures(const std::string& id,
                                   const std::string& category,
                                   const std::string& q, int limit,
                                   int offset) const;
  nlohmann::json listener_capture(const std::string& id,
                                  const std::string& cid) const;
  nlohmann::json listener_capture_export(const std::string& id,
                                         const std::string& cid,
                                         const std::string& format) const;
  bool listener_clear_captures(const std::string& id, std::string* error);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace uvscope

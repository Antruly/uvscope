#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "store.h"

namespace uvscope {

// What the routing rules decide for one CONNECT. `deny` is explicit so a
// malformed upstream (missing host/port, undecryptable password) fails the
// connection instead of silently falling back to a direct dial. `http` picks
// the upstream protocol: SOCKS5 by default, HTTP CONNECT when the rule says
// "http" (libuvcpp 1.13.1+).
struct Socks5RoutePlan {
  bool upstream = false;
  bool deny = false;
  bool http = false;
  std::string host;
  int port = 0;
  std::string username;
  std::string password;
};

using Socks5RouteDecider =
    std::function<Socks5RoutePlan(const std::string& host, int port)>;

// SOCKS5 server runtimes. Each running server owns its own libuv loop and
// thread (uvcpp_socks5_server keeps its loop private), so a slow handshake or
// an idle session can never stall the control plane. Web handlers only enqueue
// start/stop commands and read snapshots.
class Socks5Manager {
 public:
  explicit Socks5Manager(std::string executable_path = "");
  ~Socks5Manager();

  Socks5Manager(const Socks5Manager&) = delete;
  Socks5Manager& operator=(const Socks5Manager&) = delete;

  // Configs are persisted by Store; the manager owns the runtime. Methods are
  // thread-safe. `start_server` blocks until the listener is bound or failed.
  bool add_server(const Socks5ServerConfig& config, std::string* error);
  bool start_server(const std::string& id, std::string* error);
  bool stop_server(const std::string& id, std::string* error);
  bool remove_server(const std::string& id, std::string* error);
  // Cheap thread-safe liveness check used by the desired-state supervisor.
  bool server_running(const std::string& id) const;
  nlohmann::json servers() const;
  nlohmann::json server(const std::string& id) const;
  nlohmann::json server_events(const std::string& id, std::uint64_t after,
                               int limit) const;
  nlohmann::json server_sessions(const std::string& id) const;

  // Consulted once per CONNECT. Set it before servers are added; servers
  // created later copy the current value.
  void set_route_decider(Socks5RouteDecider decider);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace uvscope

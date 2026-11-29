#pragma once

#if defined(_WIN32)

#include <cstdint>
#include <string>

#include <handle/uvcpp_loop.h>
#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>

#include "transparent/flow_table.h"

namespace uvscope {
namespace transparent {

// Verifies that the SOCKS5 endpoint answers the greeting (and authentication)
// before any traffic is redirected. Capturing without a working endpoint would
// fail every new connection on the machine, so the helper refuses to start.
bool probe_socks5(const std::string& host, int port,
                  const std::string& username, const std::string& password,
                  std::string* error);

// The local relay the capture engine redirects to. Each accepted connection
// looks up its original destination in the FlowTable and tunnels through
// uvscope's SOCKS5 server (libuvcpp owns every byte of that path).
class Relay {
 public:
  Relay(FlowTable& flows, std::string proxy_host, int proxy_port,
        std::string username, std::string password);
  ~Relay();

  Relay(const Relay&) = delete;
  Relay& operator=(const Relay&) = delete;

  bool start(std::string* error);
  std::uint16_t port() const { return port_; }
  void run();
  // One non-blocking iteration; used by the run loop so a console interrupt
  // never has to call uv_stop() from another thread.
  void poll_once();
  void stop();

 private:
  void on_accept(uvcpp::uvcpp_tcp_client* client);

  FlowTable& flows_;
  std::string proxy_host_;
  int proxy_port_ = 0;
  std::string username_;
  std::string password_;
  uvcpp::uvcpp_loop loop_;
  uvcpp::uvcpp_tcp_server server_{&loop_};
  std::uint16_t port_ = 0;
};

}  // namespace transparent
}  // namespace uvscope

#endif  // _WIN32

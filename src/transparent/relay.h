#pragma once

#if defined(_WIN32) || defined(__linux__)

#include <cstdint>
#include <functional>
#include <string>

#include <handle/uvcpp_loop.h>
#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>

namespace uvscope {
namespace transparent {

// Recovers the destination the application originally asked for. Windows uses
// the FlowTable filled by the WinDivert capture; Linux asks the kernel with
// SO_ORIGINAL_DST on the redirected socket.
using OriginalDestination = std::function<bool(uvcpp::uvcpp_tcp_client* client,
                                               std::string* host, int* port)>;

// Verifies that the SOCKS5 endpoint answers the greeting (and authentication)
// before any traffic is redirected. Capturing without a working endpoint would
// fail every redirected connection, so the helper refuses to start.
bool probe_socks5(const std::string& host, int port,
                  const std::string& username, const std::string& password,
                  std::string* error);

// The local relay the redirect sends connections to. Each accepted connection
// resolves its original destination and tunnels through uvscope's SOCKS5 server
// (libuvcpp owns every byte of that path).
class Relay {
 public:
  Relay(std::string proxy_host, int proxy_port, std::string username,
        std::string password, OriginalDestination resolve);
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

  std::string proxy_host_;
  int proxy_port_ = 0;
  std::string username_;
  std::string password_;
  OriginalDestination resolve_;
  uvcpp::uvcpp_loop loop_;
  uvcpp::uvcpp_tcp_server server_{&loop_};
  std::uint16_t port_ = 0;
};

}  // namespace transparent
}  // namespace uvscope

#endif  // _WIN32 || __linux__

#include "transparent/relay.h"

#include <cstdio>
#include <deque>
#include <memory>
#include <utility>
#include <string>

#include <net/uvcpp_socks5_client.h>
#include <uvcpp/uvcpp_buf.h>

namespace uvscope {
namespace transparent {
namespace {

// One redirected application connection and its tunnel. Callbacks hold a
// shared_ptr so the object outlives whichever side closes first.
struct Session : std::enable_shared_from_this<Session> {
  Session(uvcpp::uvcpp_loop* loop, uvcpp::uvcpp_tcp_client* client,
          std::uint16_t app_port, std::string destination, int destination_port,
          std::string proxy_host, int proxy_port, std::string username,
          std::string password)
      : loop(loop),
        client(client),
        app_port(app_port),
        dst_ip(std::move(destination)),
        dst_port(destination_port),
        proxy_host(std::move(proxy_host)),
        proxy_port(proxy_port),
        username(std::move(username)),
        password(std::move(password)) {}

  void start() {
    const std::shared_ptr<Session> self = shared_from_this();
    client->add_close_observer([self] {
      self->closed = true;
      self->client = nullptr;
      if (self->socks) self->socks->close();
    });
    // The application usually sends its first bytes right after the TCP
    // handshake, before the SOCKS5 tunnel is up. Register the read callback
    // now and buffer; an unregistered uvcpp_tcp_client discards the data.
    client->read_start([self](uvcpp::uvcpp_buf* buffer) {
      if (self->closed || buffer == nullptr || buffer->size() == 0) return;
      self->to_up.emplace_back(buffer->get_const_data(), buffer->size());
      self->pump_up(self);
    });
    socks.reset(new uvcpp::uvcpp_socks5_client(loop));
    if (!username.empty()) socks->set_credentials(username, password);
    const int rc = socks->connect(
        proxy_host, proxy_port, [self](int status) {
          if (status != 0 || self->closed) {
            self->fail();
            return;
          }
          const int target_rc = self->socks->connect_target(
              self->dst_ip, self->dst_port, [self](int target_status) {
                if (target_status != 0 || self->closed) {
                  self->fail();
                  return;
                }
                self->start_pumps();
              });
          if (target_rc != 0) self->fail();
        });
    if (rc != 0) fail();
  }

  void start_pumps() {
    const std::shared_ptr<Session> self = shared_from_this();
    tunnel_ready = true;
    socks->read_start([self](uvcpp::uvcpp_buf* buffer) {
      if (self->closed || buffer == nullptr || buffer->size() == 0) return;
      self->to_down.emplace_back(buffer->get_const_data(), buffer->size());
      self->pump_down(self);
    });
    pump_up(self);
  }

  void pump_up(const std::shared_ptr<Session>& self) {
    if (!tunnel_ready) return;
    while (!closed && !up_busy && !to_up.empty()) {
      up_busy = true;
      const std::string chunk = std::move(to_up.front());
      to_up.pop_front();
      const int rc = socks->write(chunk.data(), chunk.size(), [self](int status) {
        self->up_busy = false;
        if (status != 0) {
          self->fail();
          return;
        }
        self->pump_up(self);
      });
      if (rc != 0) {
        up_busy = false;
        fail();
        return;
      }
    }
  }

  void pump_down(const std::shared_ptr<Session>& self) {
    while (!closed && !down_busy && !to_down.empty()) {
      down_busy = true;
      const std::string chunk = std::move(to_down.front());
      to_down.pop_front();
      const int rc =
          client->write(chunk.data(), chunk.size(), [self](int status) {
            self->down_busy = false;
            if (status != 0) {
              self->fail();
              return;
            }
            self->pump_down(self);
          });
      if (rc != 0) {
        down_busy = false;
        fail();
        return;
      }
    }
  }

  void fail() {
    if (closed) return;
    std::fprintf(stderr, "relay: session for port %u failed\n",
                 static_cast<unsigned>(app_port));
    closed = true;
    if (socks) socks->close();
    if (client) client->close();
  }

  uvcpp::uvcpp_loop* loop = nullptr;
  uvcpp::uvcpp_tcp_client* client = nullptr;
  std::unique_ptr<uvcpp::uvcpp_socks5_client> socks;
  std::uint16_t app_port = 0;
  std::string dst_ip;
  int dst_port = 0;
  std::string proxy_host;
  int proxy_port = 0;
  std::string username;
  std::string password;
  std::deque<std::string> to_up;
  std::deque<std::string> to_down;
  bool up_busy = false;
  bool down_busy = false;
  bool closed = false;
  bool tunnel_ready = false;
};

}  // namespace

bool probe_socks5(const std::string& host, int port,
                  const std::string& username, const std::string& password,
                  std::string* error) {
  uvcpp::uvcpp_loop loop;
  uvcpp::uvcpp_socks5_client client(&loop);
  if (!username.empty()) client.set_credentials(username, password);
  const int rc = client.connect_wait(host, port, 3000);
  if (rc != 0) {
    if (error) {
      *error = "uvscope SOCKS5 " + host + ":" + std::to_string(port) +
               " is not usable (error " + std::to_string(rc) + ")";
    }
    return false;
  }
  client.close();
  return true;
}

Relay::Relay(std::string proxy_host, int proxy_port, std::string username,
             std::string password, OriginalDestination resolve)
    : proxy_host_(std::move(proxy_host)),
      proxy_port_(proxy_port),
      username_(std::move(username)),
      password_(std::move(password)),
      resolve_(std::move(resolve)) {}

Relay::~Relay() { stop(); }

bool Relay::start(std::string* error) {
  int rc = server_.bind("0.0.0.0", 0);
  if (rc != 0) {
    if (error) {
      *error = "relay bind failed (error " + std::to_string(rc) + ")";
    }
    return false;
  }
  struct sockaddr_in name;
  int name_length = static_cast<int>(sizeof(name));
  if (server_.get_tcp() == nullptr ||
      server_.get_tcp()->getsockname(reinterpret_cast<struct sockaddr*>(&name),
                                     &name_length) != 0) {
    if (error) *error = "relay could not read its bound port";
    return false;
  }
  port_ = ntohs(name.sin_port);
  rc = server_.listen([this](uvcpp::uvcpp_tcp_client* client) {
    on_accept(client);
  });
  if (rc != 0) {
    if (error) {
      *error = "relay listen failed (error " + std::to_string(rc) + ")";
    }
    return false;
  }
  return true;
}

void Relay::run() { loop_.run(UV_RUN_DEFAULT); }

void Relay::poll_once() { loop_.run(UV_RUN_NOWAIT); }

void Relay::stop() {
  server_.stop();
  loop_.stop();
}

void Relay::on_accept(uvcpp::uvcpp_tcp_client* client) {
  if (client == nullptr) return;
  std::string destination;
  int destination_port = 0;
  if (!resolve_ || !resolve_(client, &destination, &destination_port) ||
      destination_port <= 0) {
    // Not one of ours: the relay port can be reached directly on loopback.
    client->close();
    return;
  }
  std::fprintf(stderr, "relay: -> %s:%d\n", destination.c_str(),
               destination_port);
  auto session = std::make_shared<Session>(
      &loop_, client, 0, std::move(destination), destination_port, proxy_host_,
      proxy_port_, username_, password_);
  session->start();
}

}  // namespace transparent
}  // namespace uvscope

#include "transport_manager.h"

#include "listener_child.h"
#include "capture_store.h"
#include "mitm_certs.h"
#include "mysql_protocol.h"
#include "protocol_sniff.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <uv.h>
#include <handle/uvcpp_async.h>
#include <handle/uvcpp_loop.h>
#include <net/uvcpp_net_read.h>
#include <net/uvcpp_tcp_client.h>
#include <net/uvcpp_tcp_server.h>

#include "util.h"

namespace uvscope {
namespace {

constexpr std::size_t kMaxSessions = 64;
constexpr std::size_t kMaxRetainedSessions = 128;
constexpr std::size_t kMaxPayload = 1024 * 1024;
constexpr std::size_t kMaxQueuedBytes = 1024 * 1024;
constexpr std::size_t kMaxEventPayload = 64 * 1024;
constexpr std::size_t kMaxEventBytes = 512 * 1024;
constexpr std::size_t kMaxEventCount = 2000;
constexpr std::int64_t kForwardConnectTimeoutMs = 5000;
constexpr std::int64_t kTlsHandshakeTimeoutMs = 10000;
constexpr std::int64_t kUdpForwardIdleMs = 60000;
constexpr std::size_t kUdpForwardMaxPending = 64 * 1024;
constexpr std::size_t kMaxSniffPendingBytes = 64 * 1024;

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool decode_payload(const std::string& payload, const std::string& encoding,
                    std::string* bytes, std::string* error) {
  if (lower(encoding) == "hex") {
    const auto decoded = hex_decode(payload);
    if (!decoded) {
      if (error) *error = "payload is not valid hex";
      return false;
    }
    *bytes = *decoded;
  } else {
    *bytes = payload;
  }
  if (bytes->size() > kMaxPayload) {
    if (error) *error = "payload exceeds the 1 MiB session limit";
    return false;
  }
  return true;
}

nlohmann::json bytes_json(const std::string& bytes) {
  const std::size_t kept_size = std::min(bytes.size(), kMaxEventPayload);
  const std::string kept = bytes.substr(0, kept_size);
  const bool printable = std::all_of(kept.begin(), kept.end(), [](unsigned char c) {
    return c == '\n' || c == '\r' || c == '\t' || (c >= 0x20 && c < 0x7F);
  });
  nlohmann::json out;
  out["length"] = bytes.size();
  out["truncated"] = kept_size != bytes.size();
  out["hex"] = hex_encode(kept, true);
  out["encoding"] = printable ? "utf8" : "base64";
  if (printable) {
    out["text"] = kept;
  } else {
    out["base64"] = base64_encode(kept);
  }
  return out;
}

const char* state_name(const std::string& state) { return state.c_str(); }

}  // namespace

struct TransportManager::Impl {
  struct StoredEvent {
    nlohmann::json json;
    std::size_t bytes = 0;
  };

  struct Session {
    std::string id;
    std::string host;
    int port = 0;
    int connect_timeout_ms = 15000;
    std::string state = "connecting";
    std::string error;
    std::string close_reason;
    std::string created_at;
    std::string connected_at;
    std::string closed_at;
    std::int64_t created_ms = 0;
    std::uint64_t sent_bytes = 0;
    std::uint64_t received_bytes = 0;
    std::uint64_t next_seq = 1;
    std::size_t queued_writes = 0;
    std::size_t queued_bytes = 0;
    Socks5Proxy proxy;
    std::string proxy_error_class;
    std::deque<StoredEvent> events;
    std::size_t event_bytes = 0;
  };

  struct Active {
    uvcpp::uvcpp_tcp_client* client = nullptr;
    bool writing = false;
    std::string current_payload;
    std::deque<std::pair<std::string, std::size_t>> writes;
    std::size_t queued_bytes = 0;
  };

  struct Accepted {
    std::string id;
    std::string peer;
    std::string state = "connected";
    std::string error;
    std::string connected_at;
    std::string closed_at;
    uvcpp::uvcpp_tcp_client* client = nullptr;
    std::uint64_t sent_bytes = 0;
    std::uint64_t received_bytes = 0;
    std::uint64_t next_seq = 1;
    bool writing = false;
    std::string current_payload;
    std::deque<std::pair<std::string, std::size_t>> writes;
    std::size_t queued_bytes = 0;
    std::size_t forward_queued_writes = 0;
    std::deque<StoredEvent> events;
    std::size_t event_bytes = 0;
  };

  struct ResolveCtx;
  struct UdpResolveCtx;
  struct ForwardUpstreamCtx;

  struct ForwardWriteQueue {
    std::deque<std::string> items;
    std::string current;
    std::size_t current_offset = 0;
    std::size_t pending_bytes = 0;
    bool writing = false;
    std::size_t count() const { return items.size() + (writing ? 1 : 0); }
  };

  struct TlsEndpoint {
    SSL* ssl = nullptr;
    BIO* rbio = nullptr;
    BIO* wbio = nullptr;
    bool handshake_done = false;
    bool socket_writing = false;
    bool tls_closed = false;
    std::string write_buf;
  };

  struct ForwardSession {
    enum class TlsPhase { None, ClientHandshake, UpstreamConnect, UpstreamHandshake, Ready,
                          MysqlWaitGreeting, MysqlWaitClient, MysqlTlsHandshake };

    std::string listener_id;
    std::string session_id;
    std::string forward_host;
    int forward_port = 0;
    std::string fallback_host;
    bool sniff = false;
    bool intercept_https = false;
    uvcpp::uvcpp_tcp_client* client = nullptr;  // accepted; owned by the server
    uv_tcp_t* upstream_handle = nullptr;        // raw libuv handle on this loop
    ForwardUpstreamCtx* upstream_ctx = nullptr;
    bool upstream_connected = false;
    bool closed = false;
    uv_timer_t* connect_timer = nullptr;
    uv_getaddrinfo_t* resolve_req = nullptr;
    ResolveCtx* resolve_ctx = nullptr;
    ForwardWriteQueue c2s;
    ForwardWriteQueue s2c;
    // Sniff state (loop thread only).
    ForwardProtocol protocol = ForwardProtocol::NeedMore;
    std::string prefix;
    std::string pending_s2c;
    TlsClientHelloParser tls;
    bool tls_reported = false;
    std::unique_ptr<Http1Parser> req_parser;
    std::unique_ptr<Http1Parser> resp_parser;
    bool req_failed = false;
    bool resp_failed = false;
    Http1ExchangeTracker tracker;
    // Plain MySQL sniff state (loop thread only).
    std::unique_ptr<MysqlFramer> mysql_c2s_framer;
    std::unique_ptr<MysqlFramer> mysql_s2c_framer;
    std::unique_ptr<MysqlConversationParser> mysql_parser;
    std::string mysql_category = "plain-mysql";
    bool mysql_failed = false;
    // HTTPS / MySQL-TLS interception state (loop thread only).
    SSL_CTX* server_ctx = nullptr;
    SSL_CTX* upstream_ctx_ssl = nullptr;
    TlsEndpoint client_tls;    // server role, faces the accepted client
    TlsEndpoint upstream_tls;  // client role, faces the upstream target
    TlsPhase phase = TlsPhase::None;
    TlsClientHelloParser client_hello;
    bool client_hello_done = false;
    std::string client_sni;
    // MySQL TLS interception / plaintext fallback state.
    bool intercept_mysql = false;
    bool mysql_tls_active = false;
    bool mysql_plain = false;
    std::string mysql_upstream_raw;
    std::string mysql_client_raw;
  };

  struct ForwardUpstreamCtx {
    Impl* impl = nullptr;
    std::shared_ptr<ForwardSession> session;
    uv_connect_t connect_req{};
    uv_write_t write_req{};
  };

  struct ResolveCtx {
    Impl* impl = nullptr;
    std::shared_ptr<ForwardSession> session;
    uv_getaddrinfo_t req{};
  };

  struct ConnectTimerCtx {
    Impl* impl = nullptr;
    std::shared_ptr<ForwardSession> session;
  };

  struct UdpMapping {
    std::string listener_id;
    std::string peer_key;
    std::string forward_host;
    int forward_port = 0;
    struct sockaddr_storage client_addr {};
    int client_addr_len = 0;
    struct sockaddr_storage upstream_addr {};
    int upstream_addr_len = 0;
    uv_udp_t* handle = nullptr;
    bool resolved = false;
    bool closed = false;
    std::int64_t last_active_ms = 0;
    uv_getaddrinfo_t* resolve_req = nullptr;
    UdpResolveCtx* resolve_ctx = nullptr;
    std::deque<std::string> pending;
    std::size_t pending_bytes = 0;
  };

  struct UdpHandleCtx {
    Impl* impl = nullptr;
    std::shared_ptr<UdpMapping> mapping;
  };

  struct UdpResolveCtx {
    Impl* impl = nullptr;
    std::shared_ptr<UdpMapping> mapping;
    uv_getaddrinfo_t req{};
  };

  struct UdpForwardSendCtx {
    Impl* impl = nullptr;
    std::string listener_id;
    std::string peer_key;
    bool to_client = false;
    struct sockaddr_storage dest {};
    int dest_len = 0;
    std::string payload;
    uv_udp_send_t req{};
  };

  struct Listener {
    ListenerConfig config;
    std::shared_ptr<ListenerChildService> child;
    std::string state = "stopped";
    std::string error;
    std::string started_at;
    std::string stopped_at;
    std::uint64_t next_seq = 1;
    std::uint64_t datagrams = 0;
    std::string last_peer;
    std::deque<StoredEvent> events;
    std::size_t event_bytes = 0;
    uvcpp::uvcpp_tcp_server* tcp = nullptr;
    uv_udp_t* udp = nullptr;
    std::map<std::string, std::shared_ptr<Accepted>> sessions;
    std::map<std::string, std::shared_ptr<UdpMapping>> udp_forwards;
    CaptureStore captures;
    TrafficLog traffic;
    std::uint64_t received_bytes = 0;
    std::uint64_t sent_bytes = 0;
    // Resolved certificate material for the active interception listener.
    // Never serialized into snapshots or events.
    std::string runtime_cert_pem;
    std::string runtime_key_pem;
    bool runtime_ephemeral = false;
    // Loop-thread only TLS contexts owned by a running listener.
    SSL_CTX* tls_server_ctx = nullptr;
    SSL_CTX* tls_client_ctx = nullptr;
  };

  struct UdpContext {
    Impl* impl = nullptr;
    std::string listener_id;
  };

  struct UdpSendContext {
    Impl* impl = nullptr;
    std::string listener_id;
    std::string peer;
    std::string payload;
    uv_udp_send_t req{};
  };

  std::thread thread;
  std::mutex ready_mutex;
  std::condition_variable ready_cv;
  bool ready = false;
  std::string start_error;

  uvcpp::uvcpp_loop* loop = nullptr;
  uvcpp::uvcpp_async* wake = nullptr;
  uv_timer_t* sweep_timer = nullptr;

  mutable std::mutex command_mutex;
  bool accepting = true;
  std::vector<std::function<void()>> commands;

  std::string executable_path;
  mutable std::mutex state_mutex;
  std::map<std::string, std::shared_ptr<Session>> sessions;

  std::map<std::string, std::shared_ptr<Listener>> listeners;
  std::filesystem::path certs_dir;

  mutable std::mutex traffic_sink_mutex;
  std::function<void(const std::string&, const nlohmann::json&)> traffic_sink;

  void set_traffic_sink(
      std::function<void(const std::string&, const nlohmann::json&)> sink) {
    std::lock_guard<std::mutex> lock(traffic_sink_mutex);
    traffic_sink = std::move(sink);
  }

  // Deliberately never called with state_mutex held so a slow or re-entrant
  // sink can never invert the transport lock order.
  void emit_traffic(const std::string& listener_id,
                    const nlohmann::json& message) {
    std::function<void(const std::string&, const nlohmann::json&)> sink;
    {
      std::lock_guard<std::mutex> lock(traffic_sink_mutex);
      sink = traffic_sink;
    }
    if (sink) sink(listener_id, message);
  }

  void emit_traffic_event(const std::string& listener_id,
                          const nlohmann::json& event) {
    if (event.is_null()) return;
    emit_traffic(listener_id, {{"type", "traffic"}, {"event", event}});
  }

  // Loop-thread only.
  std::map<std::string, std::unique_ptr<Active>> active;
  std::vector<uvcpp::uvcpp_tcp_client*> retired;
  std::vector<uvcpp::uvcpp_tcp_server*> retired_servers;
  std::map<std::string, std::shared_ptr<ForwardSession>> forward_sessions;
  std::vector<SSL*> retired_ssl;

  uv_loop_t* loop_uv() const {
    return loop == nullptr ? nullptr : reinterpret_cast<uv_loop_t*>(loop->get_handle());
  }

  bool post(std::function<void()> fn) {
    std::lock_guard<std::mutex> lock(command_mutex);
    if (!accepting) return false;
    commands.push_back(std::move(fn));
    if (wake != nullptr) wake->send();
    return true;
  }

  bool post_wait(std::function<void()> fn, int timeout_ms = 5000) {
    struct Waiter {
      std::mutex mutex;
      std::condition_variable cv;
      bool done = false;
    };
    auto waiter = std::make_shared<Waiter>();
    if (!post([fn = std::move(fn), waiter]() mutable {
          fn();
          {
            std::lock_guard<std::mutex> lock(waiter->mutex);
            waiter->done = true;
          }
          waiter->cv.notify_all();
        })) {
      return false;
    }
    std::unique_lock<std::mutex> lock(waiter->mutex);
    return waiter->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                               [&waiter] { return waiter->done; });
  }

  void drain() {
    std::vector<std::function<void()>> local;
    {
      std::lock_guard<std::mutex> lock(command_mutex);
      local.swap(commands);
    }
    for (auto& fn : local) fn();
  }

  std::shared_ptr<Session> session_locked(const std::string& id) const {
    const auto it = sessions.find(id);
    return it == sessions.end() ? nullptr : it->second;
  }

  void add_event_locked(Session& session, nlohmann::json event) {
    event["seq"] = session.next_seq++;
    event["at"] = now_iso8601();
    const std::string serialized = event.dump();
    session.events.push_back({std::move(event), serialized.size()});
    session.event_bytes += serialized.size();
    while (session.events.size() > kMaxEventCount ||
           session.event_bytes > kMaxEventBytes) {
      session.event_bytes -= session.events.front().bytes;
      session.events.pop_front();
    }
  }

  void add_event(const std::string& id, nlohmann::json event) {
    std::lock_guard<std::mutex> lock(state_mutex);
    auto session = session_locked(id);
    if (!session) return;
    add_event_locked(*session, std::move(event));
  }

  nlohmann::json snapshot_locked(const Session& session) const {
    return {{"id", session.id},
            {"transport", "tcp"},
            {"host", session.host},
            {"port", session.port},
            {"state", state_name(session.state)},
            {"error", session.error},
            {"closeReason", session.close_reason},
            {"createdAt", session.created_at},
            {"connectedAt", session.connected_at},
            {"closedAt", session.closed_at},
            {"sentBytes", session.sent_bytes},
            {"receivedBytes", session.received_bytes},
            {"nextSeq", session.next_seq - 1},
            {"queuedWrites", session.queued_writes},
            {"queuedBytes", session.queued_bytes},
            {"proxy", socks5_proxy_json(session.proxy)},
            {"proxyErrorClass", session.proxy_error_class}};
  }

  void append_event(std::deque<StoredEvent>& events, std::size_t& bytes,
                    std::uint64_t& seq, nlohmann::json event) {
    event["seq"] = seq++;
    event["at"] = now_iso8601();
    const std::string serialized = event.dump();
    events.push_back({std::move(event), serialized.size()});
    bytes += serialized.size();
    while (events.size() > kMaxEventCount || bytes > kMaxEventBytes) {
      bytes -= events.front().bytes;
      events.pop_front();
    }
  }

  std::shared_ptr<Listener> listener_locked(const std::string& id) const {
    const auto it = listeners.find(id);
    return it == listeners.end() ? nullptr : it->second;
  }

  void listener_event_locked(Listener& listener, nlohmann::json event) {
    append_event(listener.events, listener.event_bytes, listener.next_seq,
                 std::move(event));
  }

  void accepted_event_locked(Accepted& session, nlohmann::json event) {
    append_event(session.events, session.event_bytes, session.next_seq,
                 std::move(event));
  }

  std::string peer_string(uvcpp::uvcpp_tcp_client* client) const {
    if (client == nullptr) return std::string();
    uvcpp::uvcpp_tcp* tcp = client->get_tcp();
    if (tcp == nullptr) return std::string();
    struct sockaddr_storage storage;
    std::memset(&storage, 0, sizeof(storage));
    int len = static_cast<int>(sizeof(storage));
    if (tcp->getpeername(reinterpret_cast<struct sockaddr*>(&storage), &len) != 0) {
      return std::string();
    }
    char ip[INET6_ADDRSTRLEN] = {0};
    int port = 0;
    if (storage.ss_family == AF_INET) {
      auto* addr = reinterpret_cast<struct sockaddr_in*>(&storage);
      uv_ip4_name(addr, ip, sizeof(ip));
      port = ntohs(addr->sin_port);
    } else if (storage.ss_family == AF_INET6) {
      auto* addr = reinterpret_cast<struct sockaddr_in6*>(&storage);
      uv_ip6_name(addr, ip, sizeof(ip));
      port = ntohs(addr->sin6_port);
    } else {
      return std::string();
    }
    return std::string(ip) + ":" + std::to_string(port);
  }

  nlohmann::json accepted_snapshot_locked(const Accepted& session) const {
    return {{"id", session.id},
            {"peer", session.peer},
            {"state", state_name(session.state)},
            {"error", session.error},
            {"connectedAt", session.connected_at},
            {"closedAt", session.closed_at},
            {"sentBytes", session.sent_bytes},
            {"receivedBytes", session.received_bytes},
            {"nextSeq", session.next_seq - 1},
            {"queuedWrites",
             session.writes.size() + session.forward_queued_writes +
                 (session.writing ? 1 : 0)},
            {"queuedBytes", session.queued_bytes}};
  }

  nlohmann::json listener_snapshot_locked(const Listener& listener) const {
    std::size_t active_sessions = 0;
    for (const auto& item : listener.sessions) {
      if (item.second->state == "connected") ++active_sessions;
    }
    return {{"id", listener.config.id},
            {"transport", listener.config.transport},
            {"name", listener.config.name},
            {"host", listener.config.host},
            {"port", listener.config.port},
            {"autoStart", listener.config.auto_start},
            {"isolated", listener.config.isolated},
            {"forwardHost", listener.config.forward_host},
            {"forwardPort", listener.config.forward_port},
            {"sniff", listener.config.sniff},
            {"intercept", listener.config.intercept},
            {"hasCertKey", !listener.config.cert_id.empty() ||
                               listener.config.has_custom_cert},
            {"cacheLimitBytes", listener.config.cache_limit_bytes},
            {"captureCount", listener.captures.count()},
            {"captureBytes", listener.captures.bytes()},
            {"trafficNextSeq", listener.traffic.next_seq()},
            {"receivedBytes", listener.received_bytes},
            {"sentBytes", listener.sent_bytes},
            {"pid", 0},
            {"state", state_name(listener.state)},
            {"error", listener.error},
            {"startedAt", listener.started_at},
            {"stoppedAt", listener.stopped_at},
            {"sessionCount", listener.sessions.size()},
            {"activeSessions", active_sessions},
            {"datagrams", listener.datagrams},
            {"lastPeer", listener.last_peer},
            {"nextSeq", listener.next_seq - 1}};
  }

  void mark_connected(const std::string& id) {
    std::lock_guard<std::mutex> lock(state_mutex);
    auto session = session_locked(id);
    if (!session || session->state != "connecting") return;
    session->state = "connected";
    session->connected_at = now_iso8601();
    add_event_locked(*session, {{"type", "connected"}});
  }

  void mark_error(const std::string& id, const std::string& message) {
    std::lock_guard<std::mutex> lock(state_mutex);
    auto session = session_locked(id);
    if (!session || session->state == "error" || session->state == "closed") return;
    session->state = "error";
    session->error = message;
    session->closed_at = now_iso8601();
    add_event_locked(*session, {{"type", "error"}, {"error", message}});
  }

  void mark_closing(const std::string& id, const std::string& reason) {
    std::lock_guard<std::mutex> lock(state_mutex);
    auto session = session_locked(id);
    if (!session || session->state == "closed") return;
    if (session->state != "error") session->state = "closing";
    session->close_reason = reason;
  }

  void on_client_close(const std::string& id) {
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto session = session_locked(id);
      if (session && session->state != "error") {
        session->state = "closed";
        if (session->closed_at.empty()) session->closed_at = now_iso8601();
        add_event_locked(*session, {{"type", "closed"},
                                    {"reason", session->close_reason}});
      } else if (session) {
        add_event_locked(*session, {{"type", "closed"},
                                    {"reason", session->close_reason}});
      }
    }
    const auto it = active.find(id);
    if (it == active.end()) return;
    retired.push_back(it->second->client);
    active.erase(it);
  }

  void start_connect(const std::string& id, const std::string& host, int port,
                     int timeout_ms, const Socks5Proxy& proxy) {
    std::shared_ptr<Session> session;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      session = session_locked(id);
    }
    if (!session || session->state != "connecting") return;

    auto client = new uvcpp::uvcpp_tcp_client(loop);
    std::unique_ptr<Active> holder(new Active());
    holder->client = client;
    active[id] = std::move(holder);

    client->set_on_close([this, id]() { on_client_close(id); });

    if (proxy.enabled()) {
      const int proxy_rc = client->set_socks5_proxy(
          proxy.host, proxy.port, proxy.username, proxy.password);
      if (proxy_rc != 0) {
        {
          std::lock_guard<std::mutex> lock(state_mutex);
          auto session = session_locked(id);
          if (session) session->proxy_error_class = "invalid_config";
        }
        mark_error(id, "invalid SOCKS5 proxy: " + uv_error_string(proxy_rc));
        close_active(id, "invalid SOCKS5 proxy");
        return;
      }
    }

    const int rc = client->connect(host.c_str(), port, [this, id, client](int status) {
      if (status != 0) {
        std::string message = "connect failed: " + uv_error_string(status);
        std::string error_class;
        if (client->socks5_enabled()) {
          const std::string detail = client->socks5_last_error();
          if (!detail.empty()) message = "connect failed: " + detail;
          error_class = socks5_error_class(status, detail,
                                           client->socks5_proxy_connect_failed());
        }
        bool closing = false;
        {
          std::lock_guard<std::mutex> lock(state_mutex);
          auto session = session_locked(id);
          closing = session && session->state == "closing";
          if (session && !closing) session->proxy_error_class = error_class;
        }
        if (!closing) {
          mark_error(id, message);
        }
        close_active(id, "connect failed");
        return;
      }
      mark_connected(id);
      const auto it = active.find(id);
      if (it == active.end()) return;
      const int rrc = it->second->client->read_start_events(
          [this, id](uvcpp::uvcpp_tcp_client&, const uvcpp::net_read_result& result) {
            on_read(id, result);
          });
      if (rrc != 0) {
        mark_error(id, "read start failed: " + uv_error_string(rrc));
        close_active(id, "read start failed");
      }
    });
    if (rc != 0) {
      const std::string detail = client->socks5_enabled() ? client->socks5_last_error()
                                                          : std::string();
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        auto session = session_locked(id);
        if (session && client->socks5_enabled()) {
          session->proxy_error_class = socks5_error_class(
              rc, detail, client->socks5_proxy_connect_failed());
        }
      }
      mark_error(id, "connect could not start: " +
                         (detail.empty() ? uv_error_string(rc) : detail));
      close_active(id, "connect could not start");
    }
    (void)timeout_ms;
  }

  void on_read(const std::string& id, const uvcpp::net_read_result& result) {
    if (result.event == uvcpp::net_read_event::DATA) {
      if (result.data == nullptr || result.size == 0) return;
      const std::string bytes(result.data, result.size);
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        auto session = session_locked(id);
        if (!session) return;
        session->received_bytes += bytes.size();
        add_event_locked(*session, {{"type", "recv"}, {"payload", bytes_json(bytes)}});
      }
      return;
    }

    if (result.event == uvcpp::net_read_event::PEER_CLOSED) {
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        auto session = session_locked(id);
        if (session) {
          session->state = result.fin ? "closed" : "error";
          if (!result.fin) session->error = "peer reset the connection";
          session->closed_at = now_iso8601();
          session->close_reason = result.fin ? "peer closed" : "peer reset";
          add_event_locked(*session, {{"type", "peer-closed"},
                                      {"fin", result.fin}});
        }
      }
      close_active(id, result.fin ? "peer closed" : "peer reset");
      return;
    }

    mark_error(id, "read failed: " + uv_error_string(result.error));
    close_active(id, "read failed");
  }

  void enqueue_write(const std::string& id, std::string payload) {
    const auto it = active.find(id);
    if (it == active.end()) {
      add_event(id, {{"type", "error"}, {"error", "session is not connected"}});
      return;
    }
    Active& entry = *it->second;
    if (entry.queued_bytes + payload.size() > kMaxQueuedBytes) {
      add_event(id, {{"type", "error"}, {"error", "send queue is full"}});
      return;
    }
    entry.queued_bytes += payload.size();
    const std::size_t size = payload.size();
    entry.writes.emplace_back(std::move(payload), size);
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto session = session_locked(id);
      if (session) {
        session->queued_writes = entry.writes.size() + (entry.writing ? 1 : 0);
        session->queued_bytes = entry.queued_bytes;
      }
    }
    pump_write(id);
  }

  void pump_write(const std::string& id) {
    const auto it = active.find(id);
    if (it == active.end()) return;
    Active& entry = *it->second;
    if (entry.writing || entry.writes.empty()) {
      if (!entry.writing) {
        std::lock_guard<std::mutex> lock(state_mutex);
        auto session = session_locked(id);
        if (session) {
          session->queued_writes = 0;
          session->queued_bytes = 0;
        }
      }
      return;
    }
    if (entry.client == nullptr) return;

    entry.current_payload = std::move(entry.writes.front().first);
    const std::size_t size = entry.writes.front().second;
    entry.queued_bytes -= size;
    entry.writes.pop_front();
    entry.writing = true;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto session = session_locked(id);
      if (session) {
        session->queued_writes = entry.writes.size() + 1;
        session->queued_bytes = entry.queued_bytes;
      }
    }

    const int rc = entry.client->write(
        entry.current_payload.data(), entry.current_payload.size(),
        [this, id, size](int status) { on_write(id, size, status); });
    if (rc != 0) {
      entry.writing = false;
      mark_error(id, "write failed: " + uv_error_string(rc));
      close_active(id, "write failed");
    }
  }

  void on_write(const std::string& id, std::size_t size, int status) {
    const auto it = active.find(id);
    if (it == active.end()) return;
    Active& entry = *it->second;
    entry.writing = false;
    if (status == 0) {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto session = session_locked(id);
      if (session) {
        session->sent_bytes += size;
        add_event_locked(*session, {{"type", "send"},
                                    {"payload", bytes_json(entry.current_payload)}});
      }
    } else {
      mark_error(id, "write failed: " + uv_error_string(status));
      close_active(id, "write failed");
      return;
    }
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto session = session_locked(id);
      if (session) {
        session->queued_writes = entry.writes.size();
        session->queued_bytes = entry.queued_bytes;
      }
    }
    pump_write(id);
  }

  void close_active(const std::string& id, const std::string& reason) {
    const auto it = active.find(id);
    if (it == active.end()) return;
    mark_closing(id, reason);
    uvcpp::uvcpp_tcp_client* client = it->second->client;
    if (client == nullptr) {
      active.erase(it);
      return;
    }
    const int rc = client->close();
    if (rc != 0) {
      retired.push_back(client);
      active.erase(it);
      mark_error(id, "close failed: " + uv_error_string(rc));
    }
  }

  void mark_listener_error(const std::string& id, const std::string& message) {
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(id);
    if (!listener || listener->state == "error") return;
    listener->state = "error";
    listener->error = message;
    listener->stopped_at = now_iso8601();
    listener_event_locked(*listener, {{"type", "error"}, {"error", message}});
  }

  void mark_listener_listening(const std::string& id) {
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(id);
    if (!listener) return;
    listener->state = "listening";
    listener->error.clear();
    listener->started_at = now_iso8601();
    listener_event_locked(*listener, {{"type", "started"}});
  }

  void start_listener_loop(const std::string& id) {
    std::shared_ptr<Listener> listener;
    ListenerConfig config;
    std::string runtime_cert;
    std::string runtime_key;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      listener = listener_locked(id);
      if (!listener || listener->state == "listening") return;
      listener->state = "starting";
      listener->error.clear();
      config = listener->config;
      runtime_cert = listener->runtime_cert_pem;
      runtime_key = listener->runtime_key_pem;
    }

    if (config.transport == "tcp") {
      SSL_CTX* server_ctx = nullptr;
      SSL_CTX* client_ctx = nullptr;
      if (config.intercept == "https" || config.intercept == "mysql-tls") {
        if (runtime_cert.empty() || runtime_key.empty()) {
          mark_listener_error(id, "certificate material is unavailable; restart the listener");
          return;
        }
        std::string ctx_error;
        server_ctx = create_tls_server_context(runtime_cert, runtime_key, &ctx_error);
        if (server_ctx == nullptr) {
          mark_listener_error(id, "tls server context failed: " + ctx_error);
          return;
        }
        client_ctx = create_tls_client_context(&ctx_error);
        if (client_ctx == nullptr) {
          SSL_CTX_free(server_ctx);
          mark_listener_error(id, "tls client context failed: " + ctx_error);
          return;
        }
      }
      auto* server = new uvcpp::uvcpp_tcp_server(loop);
      server->set_tcp_nodelay(true);
      int rc = server->bind(config.host.c_str(), config.port);
      if (rc == 0) {
        rc = server->listen([this, id](uvcpp::uvcpp_tcp_client* client) {
          on_accept(id, client);
        });
      }
      if (rc != 0) {
        if (server_ctx != nullptr) SSL_CTX_free(server_ctx);
        if (client_ctx != nullptr) SSL_CTX_free(client_ctx);
        delete server;
        mark_listener_error(id, "bind/listen failed: " + uv_error_string(rc));
        return;
      }
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        auto current = listener_locked(id);
        if (!current) {
          if (server_ctx != nullptr) SSL_CTX_free(server_ctx);
          if (client_ctx != nullptr) SSL_CTX_free(client_ctx);
          retired_servers.push_back(server);
          return;
        }
        current->tcp = server;
        current->tls_server_ctx = server_ctx;
        current->tls_client_ctx = client_ctx;
      }
      mark_listener_listening(id);
      return;
    }

    auto* udp = new uv_udp_t();
    udp->data = new UdpContext{this, id};
    int rc = uv_udp_init(reinterpret_cast<uv_loop_t*>(loop->get_handle()), udp);
    struct sockaddr_storage storage;
    std::memset(&storage, 0, sizeof(storage));
    if (rc == 0) {
      struct sockaddr_in addr4;
      struct sockaddr_in6 addr6;
      if (uv_ip4_addr(config.host.c_str(), config.port, &addr4) == 0) {
        std::memcpy(&storage, &addr4, sizeof(addr4));
      } else if (uv_ip6_addr(config.host.c_str(), config.port, &addr6) == 0) {
        std::memcpy(&storage, &addr6, sizeof(addr6));
      } else {
        rc = UV_EINVAL;
      }
    }
    if (rc == 0) {
      rc = uv_udp_bind(udp, reinterpret_cast<const struct sockaddr*>(&storage), 0);
    }
    if (rc == 0) {
      rc = uv_udp_recv_start(udp, &Impl::udp_alloc_cb, &Impl::udp_recv_cb);
    }
    if (rc != 0) {
      uv_close(reinterpret_cast<uv_handle_t*>(udp), [](uv_handle_t* handle) {
        delete static_cast<UdpContext*>(handle->data);
        delete reinterpret_cast<uv_udp_t*>(handle);
      });
      mark_listener_error(id, "bind/receive failed: " + uv_error_string(rc));
      return;
    }
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto current = listener_locked(id);
      if (!current) {
        uv_udp_recv_stop(udp);
        uv_close(reinterpret_cast<uv_handle_t*>(udp), [](uv_handle_t* handle) {
          delete static_cast<UdpContext*>(handle->data);
          delete reinterpret_cast<uv_udp_t*>(handle);
        });
        return;
      }
      current->udp = udp;
    }
    mark_listener_listening(id);
  }

  void stop_listener_loop(const std::string& id) {
    std::shared_ptr<Listener> listener;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      listener = listener_locked(id);
      if (!listener) return;
    }

    std::vector<std::shared_ptr<ForwardSession>> listener_forwards;
    for (const auto& item : forward_sessions) {
      if (item.second && item.second->listener_id == id) {
        listener_forwards.push_back(item.second);
      }
    }
    for (const auto& forward : listener_forwards) {
      finish_forward_session(forward, "", "listener stopped");
    }

    if (listener->tcp != nullptr) {
      uvcpp::uvcpp_tcp_server* server = listener->tcp;
      listener->tcp = nullptr;
      server->stop();
      server->close_all_clients();
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        for (auto& item : listener->sessions) {
          Accepted& session = *item.second;
          if (session.state != "closed" && session.state != "error") {
            session.state = "closed";
            session.closed_at = now_iso8601();
            accepted_event_locked(session, {{"type", "closed"},
                                            {"reason", "listener stopped"}});
            listener_event_locked(*listener, {{"type", "session-closed"},
                                              {"sessionId", session.id}});
          }
          session.client = nullptr;
        }
      }
      retired_servers.push_back(server);
    }

    if (listener->tls_server_ctx != nullptr) {
      SSL_CTX_free(listener->tls_server_ctx);
      listener->tls_server_ctx = nullptr;
    }
    if (listener->tls_client_ctx != nullptr) {
      SSL_CTX_free(listener->tls_client_ctx);
      listener->tls_client_ctx = nullptr;
    }

    close_listener_udp_forwards(*listener);
    if (listener->udp != nullptr) {
      uv_udp_t* udp = listener->udp;
      listener->udp = nullptr;
      uv_udp_recv_stop(udp);
      uv_close(reinterpret_cast<uv_handle_t*>(udp), [](uv_handle_t* handle) {
        delete static_cast<UdpContext*>(handle->data);
        delete reinterpret_cast<uv_udp_t*>(handle);
      });
    }

    {
      std::lock_guard<std::mutex> lock(state_mutex);
      listener->state = "stopped";
      listener->stopped_at = now_iso8601();
      listener->runtime_cert_pem.clear();
      listener->runtime_key_pem.clear();
      listener->runtime_ephemeral = false;
      listener_event_locked(*listener, {{"type", "stopped"}});
    }
  }

  void on_accept(const std::string& listener_id, uvcpp::uvcpp_tcp_client* client) {
    auto session = std::make_shared<Accepted>();
    session->id = make_id();
    session->peer = peer_string(client);
    session->connected_at = now_iso8601();
    session->client = client;
    bool forwarding = false;
    bool sniff = false;
    bool intercept_https = false;
    bool intercept_mysql = false;
    SSL_CTX* server_ctx = nullptr;
    SSL_CTX* upstream_tls_ctx = nullptr;
    std::string forward_host;
    int forward_port = 0;
    std::string fallback_host;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(listener_id);
      if (!listener) {
        client->close();
        return;
      }
      forwarding = !listener->config.forward_host.empty();
      sniff = listener->config.sniff;
      intercept_https = listener->config.intercept == "https";
      intercept_mysql = listener->config.intercept == "mysql-tls";
      server_ctx = listener->tls_server_ctx;
      upstream_tls_ctx = listener->tls_client_ctx;
      forward_host = listener->config.forward_host;
      forward_port = listener->config.forward_port;
      fallback_host = listener->config.host;
      accepted_event_locked(*session, {{"type", "accepted"}, {"peer", session->peer}});
      listener->sessions[session->id] = session;
      listener_event_locked(*listener, {{"type", "accepted"},
                                        {"sessionId", session->id},
                                        {"peer", session->peer}});
      while (listener->sessions.size() > 128) {
        auto oldest = listener->sessions.end();
        for (auto it = listener->sessions.begin(); it != listener->sessions.end(); ++it) {
          if (it->second->state != "closed" && it->second->state != "error") continue;
          if (oldest == listener->sessions.end() ||
              it->second->connected_at < oldest->second->connected_at) {
            oldest = it;
          }
        }
        if (oldest == listener->sessions.end()) break;
        listener->sessions.erase(oldest);
      }
    }
    const std::string session_id = session->id;
    client->set_on_close([this, listener_id, session_id] {
      on_accepted_close(listener_id, session_id);
    });
    const int rc = client->read_start_events(
        [this, listener_id, session_id](uvcpp::uvcpp_tcp_client&,
                                        const uvcpp::net_read_result& result) {
          on_accepted_read(listener_id, session_id, result);
        });
    if (rc != 0) {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(listener_id);
      if (!listener) return;
      auto it = listener->sessions.find(session_id);
      if (it != listener->sessions.end()) {
        it->second->state = "error";
        it->second->error = "read start failed: " + uv_error_string(rc);
        accepted_event_locked(*it->second, {{"type", "error"},
                                            {"error", it->second->error}});
      }
      client->close();
      return;
    }
    if (forwarding) {
      start_forward(listener_id, session_id, client, forward_host, forward_port,
                    fallback_host, sniff, intercept_https, server_ctx,
                    upstream_tls_ctx, intercept_mysql);
    }
  }

  void on_accepted_close(const std::string& listener_id,
                         const std::string& session_id) {
    std::shared_ptr<ForwardSession> forward;
    const auto forward_it = forward_sessions.find(session_id);
    if (forward_it != forward_sessions.end()) {
      forward = forward_it->second;
      forward_sessions.erase(forward_it);
    }
    if (forward) {
      forward->client = nullptr;
      finish_forward_session(forward, "", "client closed");
    }
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(listener_id);
    if (!listener) return;
    auto it = listener->sessions.find(session_id);
    if (it == listener->sessions.end()) return;
    Accepted& session = *it->second;
    session.client = nullptr;
    if (session.state == "closed" || session.state == "error") return;
    session.state = "closed";
    session.closed_at = now_iso8601();
    accepted_event_locked(session, {{"type", "closed"}});
    listener_event_locked(*listener, {{"type", "session-closed"},
                                      {"sessionId", session.id}});
  }

  void on_accepted_read(const std::string& listener_id,
                        const std::string& session_id,
                        const uvcpp::net_read_result& result) {
    const auto forward_it = forward_sessions.find(session_id);
    if (forward_it != forward_sessions.end()) {
      on_forward_client_read(forward_it->second, result);
      return;
    }
    if (result.event == uvcpp::net_read_event::DATA) {
      if (result.data == nullptr || result.size == 0) return;
      const std::string bytes(result.data, result.size);
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(listener_id);
      if (!listener) return;
      auto it = listener->sessions.find(session_id);
      if (it == listener->sessions.end()) return;
      it->second->received_bytes += bytes.size();
      accepted_event_locked(*it->second, {{"type", "recv"},
                                          {"payload", bytes_json(bytes)}});
      return;
    }

    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(listener_id);
    if (!listener) return;
    auto it = listener->sessions.find(session_id);
    if (it == listener->sessions.end()) return;
    Accepted& session = *it->second;
    if (result.event == uvcpp::net_read_event::PEER_CLOSED) {
      session.state = result.fin ? "closed" : "error";
      if (!result.fin) session.error = "peer reset the connection";
      session.closed_at = now_iso8601();
      accepted_event_locked(session, {{"type", "peer-closed"}, {"fin", result.fin}});
      listener_event_locked(*listener, {{"type", "session-closed"},
                                        {"sessionId", session.id}});
    } else {
      session.state = "error";
      session.error = "read failed: " + uv_error_string(result.error);
      session.closed_at = now_iso8601();
      accepted_event_locked(session, {{"type", "error"}, {"error", session.error}});
      listener_event_locked(*listener, {{"type", "session-closed"},
                                        {"sessionId", session.id}});
    }
  }

  void enqueue_accepted_write(const std::string& listener_id,
                              const std::string& session_id,
                              std::string payload) {
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(listener_id);
    if (!listener) return;
    auto it = listener->sessions.find(session_id);
    if (it == listener->sessions.end() || it->second->client == nullptr ||
        it->second->state != "connected") {
      if (it != listener->sessions.end()) {
        accepted_event_locked(*it->second, {{"type", "error"},
                                            {"error", "session is not connected"}});
      }
      return;
    }
    Accepted& session = *it->second;
    if (session.queued_bytes + payload.size() > kMaxQueuedBytes) {
      accepted_event_locked(session, {{"type", "error"},
                                      {"error", "send queue is full"}});
      return;
    }
    const std::size_t size = payload.size();
    session.queued_bytes += size;
    session.writes.emplace_back(std::move(payload), size);
    pump_accepted_write_locked(listener_id, session_id, session);
  }

  void pump_accepted_write_locked(const std::string& listener_id,
                                  const std::string& session_id,
                                  Accepted& session) {
    if (session.writing || session.writes.empty() || session.client == nullptr) return;
    session.current_payload = std::move(session.writes.front().first);
    const std::size_t size = session.current_payload.size();
    session.queued_bytes -= size;
    session.writes.pop_front();
    session.writing = true;
    const int rc = session.client->write(
        session.current_payload.data(), session.current_payload.size(),
        [this, listener_id, session_id, size](int status) {
          on_accepted_write(listener_id, session_id, size, status);
        });
    if (rc != 0) {
      session.writing = false;
      session.state = "error";
      session.error = "write failed: " + uv_error_string(rc);
      accepted_event_locked(session, {{"type", "error"}, {"error", session.error}});
      session.client->close();
    }
  }

  void on_accepted_write(const std::string& listener_id,
                         const std::string& session_id, std::size_t size,
                         int status) {
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(listener_id);
    if (!listener) return;
    auto it = listener->sessions.find(session_id);
    if (it == listener->sessions.end()) return;
    Accepted& session = *it->second;
    session.writing = false;
    if (status == 0) {
      session.sent_bytes += size;
      accepted_event_locked(session, {{"type", "send"},
                                      {"payload", bytes_json(session.current_payload)}});
      pump_accepted_write_locked(listener_id, session_id, session);
    } else {
      session.state = "error";
      session.error = "write failed: " + uv_error_string(status);
      accepted_event_locked(session, {{"type", "error"}, {"error", session.error}});
      if (session.client != nullptr) session.client->close();
    }
  }

  static void udp_alloc_cb(uv_handle_t*, std::size_t suggested, uv_buf_t* buf) {
    char* data = static_cast<char*>(std::malloc(suggested));
    *buf = uv_buf_init(data, data == nullptr ? 0 : static_cast<unsigned int>(suggested));
  }

  static void udp_recv_cb(uv_udp_t* handle, ssize_t nread, const uv_buf_t* buf,
                          const struct sockaddr* addr, unsigned flags) {
    auto* context = static_cast<UdpContext*>(handle->data);
    if (context != nullptr && nread > 0 && addr != nullptr && buf->base != nullptr) {
      context->impl->on_udp_datagram(context->listener_id, buf->base,
                                     static_cast<std::size_t>(nread), addr,
                                     (flags & UV_UDP_PARTIAL) != 0);
    }
    std::free(buf->base);
  }

  void on_udp_datagram(const std::string& listener_id, const char* data,
                       std::size_t size, const struct sockaddr* addr, bool partial) {
    char ip[INET6_ADDRSTRLEN] = {0};
    int port = 0;
    if (addr->sa_family == AF_INET) {
      auto* in = reinterpret_cast<const struct sockaddr_in*>(addr);
      uv_ip4_name(in, ip, sizeof(ip));
      port = ntohs(in->sin_port);
    } else if (addr->sa_family == AF_INET6) {
      auto* in6 = reinterpret_cast<const struct sockaddr_in6*>(addr);
      uv_ip6_name(in6, ip, sizeof(ip));
      port = ntohs(in6->sin6_port);
    } else {
      return;
    }
    const std::string peer = std::string(ip) + ":" + std::to_string(port);
    const std::string bytes(data, size);
    bool forwarding = false;
    std::string forward_host;
    int forward_port = 0;
    nlohmann::json traffic_event;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(listener_id);
      if (!listener) return;
      listener->datagrams += 1;
      listener->last_peer = peer;
      listener_event_locked(*listener, {{"type", "datagram"},
                                        {"peer", peer},
                                        {"partial", partial},
                                        {"payload", bytes_json(bytes)}});
      if (!listener->config.forward_host.empty()) {
        forwarding = true;
        forward_host = listener->config.forward_host;
        forward_port = listener->config.forward_port;
        listener->received_bytes += bytes.size();
        traffic_event = listener->traffic.add_event(peer, "c2s", bytes);
      }
    }
    emit_traffic_event(listener_id, traffic_event);
    if (forwarding) {
      int addr_len = 0;
      if (addr->sa_family == AF_INET) {
        addr_len = static_cast<int>(sizeof(struct sockaddr_in));
      } else if (addr->sa_family == AF_INET6) {
        addr_len = static_cast<int>(sizeof(struct sockaddr_in6));
      }
      forward_udp_datagram(listener_id, peer, addr, addr_len, forward_host,
                           forward_port, bytes);
    }
  }

  bool send_udp(const std::string& listener_id, const std::string& peer_host,
                int peer_port, const std::string& payload, std::string* error) {
    std::shared_ptr<Listener> listener;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      listener = listener_locked(listener_id);
      if (!listener) {
        if (error) *error = "listener not found";
        return false;
      }
      if (listener->udp == nullptr || listener->state != "listening") {
        if (error) *error = "listener is not running";
        return false;
      }
    }
    struct sockaddr_storage storage;
    std::memset(&storage, 0, sizeof(storage));
    struct sockaddr_in addr4;
    struct sockaddr_in6 addr6;
    const struct sockaddr* addr = nullptr;
    if (uv_ip4_addr(peer_host.c_str(), peer_port, &addr4) == 0) {
      std::memcpy(&storage, &addr4, sizeof(addr4));
      addr = reinterpret_cast<const struct sockaddr*>(&storage);
    } else if (uv_ip6_addr(peer_host.c_str(), peer_port, &addr6) == 0) {
      std::memcpy(&storage, &addr6, sizeof(addr6));
      addr = reinterpret_cast<const struct sockaddr*>(&storage);
    } else {
      if (error) *error = "peer address must be a numeric IP";
      return false;
    }

    auto* context = new UdpSendContext();
    context->impl = this;
    context->listener_id = listener_id;
    context->peer = std::string(peer_host) + ":" + std::to_string(peer_port);
    context->payload = payload;
    context->req.data = context;
    uv_buf_t buf = uv_buf_init(const_cast<char*>(context->payload.data()),
                               static_cast<unsigned int>(context->payload.size()));
    const int rc = uv_udp_send(
        &context->req, listener->udp, &buf, 1, addr,
        [](uv_udp_send_t* req, int status) {
          auto* send = static_cast<UdpSendContext*>(req->data);
          if (send != nullptr) {
            send->impl->on_udp_sent(send->listener_id, send->peer,
                                    send->payload, status);
            delete send;
          }
        });
    if (rc != 0) {
      delete context;
      if (error) *error = "send failed: " + uv_error_string(rc);
      return false;
    }
    return true;
  }

  void on_udp_sent(const std::string& listener_id, const std::string& peer,
                   const std::string& payload, int status) {
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(listener_id);
    if (!listener) return;
    if (status == 0) {
      listener_event_locked(*listener, {{"type", "sent"},
                                        {"peer", peer},
                                        {"payload", bytes_json(payload)}});
    } else {
      listener_event_locked(*listener, {{"type", "error"},
                                        {"error", "send failed: " + uv_error_string(status)}});
    }
  }

  void close_accepted(const std::string& listener_id,
                      const std::string& session_id) {
    uvcpp::uvcpp_tcp_client* client = nullptr;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(listener_id);
      if (!listener) return;
      auto it = listener->sessions.find(session_id);
      if (it == listener->sessions.end()) return;
      client = it->second->client;
      if (client != nullptr && it->second->state == "connected") {
        it->second->state = "closing";
      }
    }
    if (client != nullptr) client->close();
  }

  // ---- Forwarding runtime -------------------------------------------------

  void close_forward_timer(const std::shared_ptr<ForwardSession>& fs) {
    if (!fs || fs->connect_timer == nullptr) return;
    uv_timer_t* timer = fs->connect_timer;
    fs->connect_timer = nullptr;
    uv_timer_stop(timer);
    uv_close(reinterpret_cast<uv_handle_t*>(timer), [](uv_handle_t* handle) {
      delete static_cast<ConnectTimerCtx*>(handle->data);
      delete reinterpret_cast<uv_timer_t*>(handle);
    });
  }

  void update_forward_queue_stats(const std::shared_ptr<ForwardSession>& fs) {
    if (!fs) return;
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(fs->listener_id);
    if (!listener) return;
    auto it = listener->sessions.find(fs->session_id);
    if (it == listener->sessions.end()) return;
    Accepted& session = *it->second;
    session.queued_bytes = fs->c2s.pending_bytes + fs->s2c.pending_bytes;
    session.forward_queued_writes = fs->c2s.count() + fs->s2c.count();
  }

  void flush_http_exchanges(const std::shared_ptr<ForwardSession>& fs) {
    if (!fs) return;
    auto exchanges = fs->tracker.take_exchanges();
    if (exchanges.empty()) return;
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(fs->listener_id);
    if (!listener) return;
    const std::string scheme = fs->intercept_https ? "https" : "http";
    for (auto& exchange : exchanges) {
      CaptureDraft draft = build_http_capture_draft(
          exchange.request, exchange.response, fs->session_id, fs->fallback_host,
          exchange.started_ms, exchange.duration_ms, exchange.started_at, scheme);
      listener->captures.add_http(draft);
    }
  }

  void process_http_messages(const std::shared_ptr<ForwardSession>& fs,
                             bool request_side, Http1Parser& parser) {
    auto messages = parser.take_messages();
    for (auto& message : messages) {
      if (request_side) {
        fs->tracker.on_request(std::move(message), now_ms(), now_iso8601());
      } else {
        fs->tracker.on_response(std::move(message), now_ms());
      }
    }
    if (!request_side) flush_http_exchanges(fs);
    if (parser.failed()) {
      if (request_side) {
        fs->req_failed = true;
      } else {
        fs->resp_failed = true;
      }
    }
  }

  void emit_tls_hello(const std::shared_ptr<ForwardSession>& fs,
                      const TlsClientHelloParser::Result& result) {
    nlohmann::json alpn = nlohmann::json::array();
    for (const auto& proto : result.alpn) alpn.push_back(proto);
    nlohmann::json event = {{"type", "tls-hello"},
                            {"sessionId", fs->session_id},
                            {"sni", result.sni},
                            {"alpn", alpn},
                            {"version", result.version}};
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(fs->listener_id);
    if (!listener) return;
    listener_event_locked(*listener, event);
    auto it = listener->sessions.find(fs->session_id);
    if (it != listener->sessions.end()) {
      accepted_event_locked(*it->second, std::move(event));
    }
  }

  void emit_tls_ready(const std::shared_ptr<ForwardSession>& fs) {
    if (!fs || fs->client_tls.ssl == nullptr) return;
    SSL* ssl = fs->client_tls.ssl;
    const char* version_text = SSL_get_version(ssl);
    const std::string version =
        version_text != nullptr ? std::string(version_text) : std::string();
    std::string alpn;
    const unsigned char* alpn_data = nullptr;
    unsigned int alpn_len = 0;
    SSL_get0_alpn_selected(ssl, &alpn_data, &alpn_len);
    if (alpn_data != nullptr && alpn_len > 0) {
      alpn.assign(reinterpret_cast<const char*>(alpn_data), alpn_len);
    }
    std::string sni;
    const char* ssl_sni = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    if (ssl_sni != nullptr) sni = ssl_sni;
    if (sni.empty()) sni = fs->client_sni;
    nlohmann::json event = {{"type", "tls-ready"},
                            {"sessionId", fs->session_id},
                            {"version", version},
                            {"alpn", alpn},
                            {"sni", sni}};
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(fs->listener_id);
    if (!listener) return;
    listener_event_locked(*listener, event);
    auto it = listener->sessions.find(fs->session_id);
    if (it != listener->sessions.end()) {
      accepted_event_locked(*it->second, std::move(event));
    }
  }

  void feed_http_s2c(const std::shared_ptr<ForwardSession>& fs,
                     const std::string& bytes) {
    if (fs->resp_failed || !fs->resp_parser) return;
    fs->resp_parser->feed(bytes.data(), bytes.size());
    process_http_messages(fs, false, *fs->resp_parser);
  }

  void flush_mysql_captures(const std::shared_ptr<ForwardSession>& fs) {
    if (!fs || !fs->mysql_parser) return;
    auto results = fs->mysql_parser->take_results();
    if (results.empty()) return;
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(fs->listener_id);
    if (!listener) return;
    for (const auto& result : results) {
      CaptureDraft draft =
          build_mysql_capture_draft(result, fs->session_id, fs->mysql_category);
      listener->captures.add_mysql(draft);
    }
  }

  void feed_mysql_side(const std::shared_ptr<ForwardSession>& fs,
                       bool from_client, const std::string& bytes) {
    if (!fs || fs->mysql_failed || !fs->mysql_parser || bytes.empty()) return;
    MysqlFramer& framer =
        from_client ? *fs->mysql_c2s_framer : *fs->mysql_s2c_framer;
    framer.feed(bytes.data(), bytes.size());
    if (framer.failed()) {
      fs->mysql_failed = true;
      return;
    }
    auto packets = framer.take_packets();
    for (const auto& packet : packets) {
      if (from_client) {
        fs->mysql_parser->on_client_packet(packet);
      } else {
        fs->mysql_parser->on_server_packet(packet);
      }
    }
    if (fs->mysql_parser->failed()) fs->mysql_failed = true;
    flush_mysql_captures(fs);
  }

  void begin_mysql_sniff(const std::shared_ptr<ForwardSession>& fs,
                         const std::string& category) {
    if (!fs) return;
    fs->mysql_category = category;
    fs->mysql_c2s_framer = std::make_unique<MysqlFramer>();
    fs->mysql_s2c_framer = std::make_unique<MysqlFramer>();
    fs->mysql_parser = std::make_unique<MysqlConversationParser>();
    fs->mysql_failed = false;
  }

  void sniff_c2s(const std::shared_ptr<ForwardSession>& fs,
                 const std::string& bytes) {
    if (!fs->sniff) return;
    if (fs->protocol == ForwardProtocol::Mysql) {
      feed_mysql_side(fs, true, bytes);
      return;
    }
    if (fs->protocol == ForwardProtocol::Tls) {
      if (fs->tls_reported) return;
      fs->tls.feed(bytes.data(), bytes.size());
      if (fs->tls.status() == TlsClientHelloParser::Status::Parsed) {
        fs->tls_reported = true;
        emit_tls_hello(fs, fs->tls.result());
        fs->protocol = ForwardProtocol::Other;
      } else if (fs->tls.done()) {
        fs->protocol = ForwardProtocol::Other;
      }
      return;
    }
    if (fs->protocol == ForwardProtocol::Http) {
      if (fs->req_failed || !fs->req_parser) return;
      fs->req_parser->feed(bytes.data(), bytes.size());
      process_http_messages(fs, true, *fs->req_parser);
      return;
    }
    if (fs->protocol == ForwardProtocol::Other) return;

    fs->prefix.append(bytes);
    ForwardProtocol decision = ForwardProtocol::NeedMore;
    if (!fs->prefix.empty() &&
        static_cast<unsigned char>(fs->prefix[0]) == 0x16) {
      decision = ForwardProtocol::Tls;
    } else {
      switch (classify_http_method_prefix(fs->prefix)) {
        case HttpPrefix::Http: decision = ForwardProtocol::Http; break;
        case HttpPrefix::NeedMore: decision = ForwardProtocol::NeedMore; break;
        case HttpPrefix::Other: decision = ForwardProtocol::Other; break;
      }
    }
    if (decision == ForwardProtocol::NeedMore) {
      if (fs->prefix.size() > 32) {
        fs->protocol = ForwardProtocol::Other;
        fs->prefix.clear();
        fs->pending_s2c.clear();
      }
      return;
    }
    std::string buffered = std::move(fs->prefix);
    fs->prefix.clear();
    fs->protocol = decision;
    if (decision == ForwardProtocol::Http) {
      fs->req_parser = std::make_unique<Http1Parser>(true);
      fs->resp_parser = std::make_unique<Http1Parser>(false);
      fs->req_parser->feed(buffered.data(), buffered.size());
      process_http_messages(fs, true, *fs->req_parser);
      if (!fs->pending_s2c.empty()) {
        std::string pending = std::move(fs->pending_s2c);
        fs->pending_s2c.clear();
        feed_http_s2c(fs, pending);
      }
    } else if (decision == ForwardProtocol::Tls) {
      fs->tls.feed(buffered.data(), buffered.size());
      if (fs->tls.status() == TlsClientHelloParser::Status::Parsed) {
        fs->tls_reported = true;
        emit_tls_hello(fs, fs->tls.result());
        fs->protocol = ForwardProtocol::Other;
      } else if (fs->tls.done()) {
        fs->protocol = ForwardProtocol::Other;
      }
    } else {
      fs->pending_s2c.clear();
    }
  }

  void sniff_s2c(const std::shared_ptr<ForwardSession>& fs,
                 const std::string& bytes) {
    if (!fs->sniff) return;
    if (fs->protocol == ForwardProtocol::Mysql) {
      feed_mysql_side(fs, false, bytes);
      return;
    }
    if (fs->protocol == ForwardProtocol::Http) {
      feed_http_s2c(fs, bytes);
      return;
    }
    if (fs->protocol != ForwardProtocol::NeedMore) return;
    if (fs->pending_s2c.size() + bytes.size() <= kMaxSniffPendingBytes) {
      fs->pending_s2c.append(bytes);
    } else {
      fs->pending_s2c.clear();
      fs->prefix.clear();
      fs->protocol = ForwardProtocol::Other;
      return;
    }
    // MySQL servers speak first: a server greeting is a packet whose payload
    // starts with protocol version 10 (0x0a) and whose sequence byte is 0.
    if (fs->pending_s2c.size() >= 5 &&
        static_cast<unsigned char>(fs->pending_s2c[4]) == 0x0a) {
      const std::size_t greeting_len =
          static_cast<std::size_t>(static_cast<unsigned char>(fs->pending_s2c[0])) |
          (static_cast<std::size_t>(static_cast<unsigned char>(fs->pending_s2c[1])) << 8) |
          (static_cast<std::size_t>(static_cast<unsigned char>(fs->pending_s2c[2])) << 16);
      if (greeting_len >= 1 && greeting_len <= kMaxSniffPendingBytes) {
        fs->protocol = ForwardProtocol::Mysql;
        begin_mysql_sniff(fs, "plain-mysql");
        std::string c2s_pending = std::move(fs->prefix);
        fs->prefix.clear();
        std::string s2c_pending = std::move(fs->pending_s2c);
        fs->pending_s2c.clear();
        if (!c2s_pending.empty()) feed_mysql_side(fs, true, c2s_pending);
        if (!s2c_pending.empty()) feed_mysql_side(fs, false, s2c_pending);
      }
    }
  }

  // Decrypted HTTPS plaintext is already application data: only HTTP/1.x is
  // parsed (never classify it as a TLS stream again).
  void sniff_https_c2s(const std::shared_ptr<ForwardSession>& fs,
                       const std::string& bytes) {
    if (!fs || !fs->sniff) return;
    if (fs->protocol == ForwardProtocol::Http) {
      if (fs->req_failed || !fs->req_parser) return;
      fs->req_parser->feed(bytes.data(), bytes.size());
      process_http_messages(fs, true, *fs->req_parser);
      return;
    }
    if (fs->protocol == ForwardProtocol::Other) return;
    fs->prefix.append(bytes);
    HttpPrefix decision = classify_http_method_prefix(fs->prefix);
    if (decision == HttpPrefix::NeedMore) {
      if (fs->prefix.size() > 32) {
        fs->protocol = ForwardProtocol::Other;
        fs->prefix.clear();
        fs->pending_s2c.clear();
      }
      return;
    }
    std::string buffered = std::move(fs->prefix);
    fs->prefix.clear();
    if (decision == HttpPrefix::Http) {
      fs->protocol = ForwardProtocol::Http;
      fs->req_parser = std::make_unique<Http1Parser>(true);
      fs->resp_parser = std::make_unique<Http1Parser>(false);
      fs->req_parser->feed(buffered.data(), buffered.size());
      process_http_messages(fs, true, *fs->req_parser);
      if (!fs->pending_s2c.empty()) {
        std::string pending = std::move(fs->pending_s2c);
        fs->pending_s2c.clear();
        feed_http_s2c(fs, pending);
      }
    } else {
      fs->protocol = ForwardProtocol::Other;
      fs->pending_s2c.clear();
    }
  }

  void sniff_https_s2c(const std::shared_ptr<ForwardSession>& fs,
                       const std::string& bytes) {
    if (!fs || !fs->sniff) return;
    if (fs->protocol == ForwardProtocol::Http) {
      feed_http_s2c(fs, bytes);
      return;
    }
    if (fs->protocol != ForwardProtocol::NeedMore) return;
    if (fs->pending_s2c.size() + bytes.size() <= kMaxSniffPendingBytes) {
      fs->pending_s2c.append(bytes);
    } else {
      fs->pending_s2c.clear();
    }
  }


  // ---- MySQL TLS interception helpers -------------------------------------

  void record_mysql_raw_traffic(const std::shared_ptr<ForwardSession>& fs,
                                bool from_client, const std::string& bytes) {
    if (!fs || bytes.empty()) return;
    nlohmann::json traffic_event;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(fs->listener_id);
      if (!listener) return;
      auto it = listener->sessions.find(fs->session_id);
      if (it == listener->sessions.end()) return;
      Accepted& session = *it->second;
      if (from_client) {
        session.received_bytes += bytes.size();
        listener->received_bytes += bytes.size();
        accepted_event_locked(session,
                              {{"type", "recv"}, {"payload", bytes_json(bytes)}});
        traffic_event = listener->traffic.add_event(fs->session_id, "c2s", bytes);
      } else {
        session.sent_bytes += bytes.size();
        listener->sent_bytes += bytes.size();
        accepted_event_locked(session,
                              {{"type", "send"}, {"payload", bytes_json(bytes)}});
        traffic_event = listener->traffic.add_event(fs->session_id, "s2c", bytes);
      }
    }
    emit_traffic_event(fs->listener_id, traffic_event);
  }

  void on_mysql_greeting_write(const std::shared_ptr<ForwardSession>& fs,
                               int status) {
    if (!fs || fs->closed) return;
    fs->client_tls.socket_writing = false;
    if (status != 0) {
      finish_forward_session(fs,
                             "client write failed: " + uv_error_string(status),
                             "write failed");
      return;
    }
    if (fs->mysql_tls_active && fs->client_tls.ssl != nullptr) {
      flush_tls_output(fs, false);
      if (fs->closed) return;
      if (!fs->client_tls.handshake_done && !fs->client_tls.socket_writing) {
        drive_client_tls(fs);
      }
    }
  }

  void write_mysql_greeting_to_client(const std::shared_ptr<ForwardSession>& fs,
                                      const std::string& bytes) {
    if (!fs || fs->closed || bytes.empty()) return;
    if (fs->client == nullptr) return;
    fs->client_tls.write_buf = bytes;
    fs->client_tls.socket_writing = true;
    const int rc = fs->client->write(
        fs->client_tls.write_buf.data(), fs->client_tls.write_buf.size(),
        [this, fs](int status) { on_mysql_greeting_write(fs, status); });
    if (rc != 0) {
      fs->client_tls.socket_writing = false;
      finish_forward_session(fs,
                             "client write failed: " + uv_error_string(rc),
                             "write failed");
    }
  }

  void on_mysql_sslrequest_write(const std::shared_ptr<ForwardSession>& fs,
                                 int status) {
    if (!fs || fs->closed) return;
    fs->upstream_tls.socket_writing = false;
    if (status != 0) {
      finish_forward_session(fs,
                             "upstream write failed: " + uv_error_string(status),
                             "write failed");
      return;
    }
    fs->upstream_tls.write_buf.clear();
    if (fs->upstream_tls.ssl != nullptr && !fs->upstream_tls.handshake_done) {
      drive_upstream_tls(fs);
    }
  }

  static void mysql_sslrequest_write_cb(uv_write_t* req, int status) {
    auto* ctx = static_cast<ForwardUpstreamCtx*>(req->data);
    if (ctx == nullptr || ctx->impl == nullptr || !ctx->session) return;
    ctx->impl->on_mysql_sslrequest_write(ctx->session, status);
  }

  void send_mysql_sslrequest_upstream(const std::shared_ptr<ForwardSession>& fs,
                                      const std::string& raw_packet) {
    if (!fs || fs->closed) return;
    if (!fs->upstream_connected || fs->upstream_handle == nullptr ||
        fs->upstream_ctx == nullptr) {
      finish_forward_session(fs, "upstream connection is unavailable",
                             "upstream connection is unavailable");
      return;
    }
    fs->upstream_tls.write_buf = raw_packet;
    fs->upstream_tls.socket_writing = true;
    uv_buf_t buf = uv_buf_init(const_cast<char*>(fs->upstream_tls.write_buf.data()),
                               static_cast<unsigned int>(
                                   fs->upstream_tls.write_buf.size()));
    fs->upstream_ctx->write_req.data = fs->upstream_ctx;
    const int rc = uv_write(&fs->upstream_ctx->write_req,
                            reinterpret_cast<uv_stream_t*>(fs->upstream_handle),
                            &buf, 1, &Impl::mysql_sslrequest_write_cb);
    if (rc != 0) {
      fs->upstream_tls.socket_writing = false;
      finish_forward_session(fs,
                             "upstream write failed: " + uv_error_string(rc),
                             "write failed");
    }
  }

  void forward_mysql_plain_c2s(const std::shared_ptr<ForwardSession>& fs,
                               const std::string& bytes) {
    if (!fs || fs->closed || bytes.empty()) return;
    record_mysql_raw_traffic(fs, true, bytes);
    feed_mysql_side(fs, true, bytes);
    enqueue_forward_write(fs, true, bytes);
  }

  void process_mysql_client_buffer(const std::shared_ptr<ForwardSession>& fs) {
    if (!fs || fs->closed) return;
    if (!fs->intercept_mysql || fs->mysql_tls_active || fs->mysql_plain) return;
    if (fs->phase != ForwardSession::TlsPhase::MysqlWaitClient) return;
    if (fs->mysql_client_raw.empty()) return;
    // A client that speaks TLS without sending an SSLRequest first is
    // non-standard for MySQL; close it explicitly instead of stalling.
    if (fs->mysql_client_raw.size() >= 2 &&
        static_cast<unsigned char>(fs->mysql_client_raw[0]) == 0x16 &&
        static_cast<unsigned char>(fs->mysql_client_raw[1]) == 0x03) {
      finish_forward_session(fs, "client sent TLS before mysql SSLRequest",
                             "mysql handshake failed");
      return;
    }
    MysqlPacket packet;
    std::string raw_packet;
    const auto status = extract_mysql_packet(&fs->mysql_client_raw, &packet,
                                             &raw_packet, kMaxSniffPendingBytes);
    if (status == MysqlExtractStatus::NeedMore) return;
    if (status == MysqlExtractStatus::Error) {
      finish_forward_session(fs, "invalid mysql client packet",
                             "mysql handshake failed");
      return;
    }
    if (is_ssl_request(packet.payload)) {
      record_mysql_raw_traffic(fs, true, raw_packet);
      feed_mysql_side(fs, true, raw_packet);
      const bool client_write_pending = fs->client_tls.socket_writing;
      std::string tls_error;
      if (!create_memory_ssl(fs->server_ctx, true, &fs->client_tls, &tls_error)) {
        finish_forward_session(
            fs,
            "client tls setup failed: " +
                (tls_error.empty() ? std::string("TLS context unavailable")
                                   : tls_error),
            "tls setup failed");
        return;
      }
      fs->client_tls.socket_writing = client_write_pending;
      if (!create_memory_ssl(fs->upstream_ctx_ssl, false, &fs->upstream_tls,
                             &tls_error)) {
        finish_forward_session(
            fs,
            "upstream tls setup failed: " +
                (tls_error.empty() ? std::string("TLS context unavailable")
                                   : tls_error),
            "upstream tls setup failed");
        return;
      }
      fs->mysql_tls_active = true;
      fs->phase = ForwardSession::TlsPhase::MysqlTlsHandshake;
      reset_forward_timer(fs, kTlsHandshakeTimeoutMs);
      send_mysql_sslrequest_upstream(fs, raw_packet);
      if (fs->closed) return;
      std::string leftover = std::move(fs->mysql_client_raw);
      fs->mysql_client_raw.clear();
      if (!leftover.empty()) {
        // The client may have coalesced its TLS ClientHello right behind the
        // SSLRequest packet; those bytes belong to the server TLS engine.
        on_tls_ciphertext(fs, true, leftover);
      }
      return;
    }
    // Plaintext MySQL fallback: no TLS requested by the client.
    fs->mysql_plain = true;
    fs->mysql_category = "plain-mysql";
    fs->phase = ForwardSession::TlsPhase::Ready;
    close_forward_timer(fs);
    forward_mysql_plain_c2s(fs, raw_packet);
    if (fs->closed) return;
    if (!fs->mysql_client_raw.empty()) {
      std::string leftover = std::move(fs->mysql_client_raw);
      fs->mysql_client_raw.clear();
      forward_mysql_plain_c2s(fs, leftover);
    }
  }

  void handle_mysql_client_data(const std::shared_ptr<ForwardSession>& fs,
                                const std::string& bytes) {
    if (!fs || fs->closed || bytes.empty()) return;
    if (fs->mysql_tls_active) {
      on_tls_ciphertext(fs, true, bytes);
      return;
    }
    if (fs->mysql_plain) {
      forward_mysql_plain_c2s(fs, bytes);
      return;
    }
    fs->mysql_client_raw.append(bytes);
    if (fs->mysql_client_raw.size() > 2 * kMaxSniffPendingBytes) {
      finish_forward_session(fs, "mysql client packet too large",
                             "mysql handshake failed");
      return;
    }
    if (fs->phase == ForwardSession::TlsPhase::MysqlWaitClient) {
      process_mysql_client_buffer(fs);
    }
  }

  void pump_forward_write(const std::shared_ptr<ForwardSession>& fs,
                          bool to_upstream) {
    if (!fs || fs->closed) return;
    if (fs->intercept_https || (fs->intercept_mysql && fs->mysql_tls_active)) {
      pump_tls_forward_write(fs, to_upstream);
      return;
    }
    ForwardWriteQueue& queue = to_upstream ? fs->c2s : fs->s2c;
    if (queue.writing || queue.items.empty()) return;
    if (to_upstream) {
      if (!fs->upstream_connected || fs->upstream_handle == nullptr ||
          fs->upstream_ctx == nullptr) {
        return;
      }
    } else if (fs->client == nullptr) {
      return;
    }
    queue.current = std::move(queue.items.front());
    queue.items.pop_front();
    queue.current_offset = 0;
    queue.writing = true;
    update_forward_queue_stats(fs);
    int rc = 0;
    if (to_upstream) {
      uv_buf_t buf = uv_buf_init(const_cast<char*>(queue.current.data()),
                                 static_cast<unsigned int>(queue.current.size()));
      fs->upstream_ctx->write_req.data = fs->upstream_ctx;
      rc = uv_write(&fs->upstream_ctx->write_req,
                    reinterpret_cast<uv_stream_t*>(fs->upstream_handle), &buf, 1,
                    &Impl::forward_tcp_write_cb);
    } else {
      rc = fs->client->write(queue.current.data(), queue.current.size(),
                             [this, fs](int status) {
                               on_forward_write(fs, false, status);
                             });
    }
    if (rc != 0) {
      queue.writing = false;
      finish_forward_session(
          fs,
          std::string(to_upstream ? "upstream write failed: " : "client write failed: ") +
              uv_error_string(rc),
          "write failed");
    }
  }

  // ---- HTTPS interception TLS helpers -------------------------------------

  static std::string ssl_error_detail() {
    const unsigned long code = ERR_get_error();
    if (code == 0) return "tls protocol error";
    char buffer[256] = {0};
    ERR_error_string_n(code, buffer, sizeof(buffer));
    return std::string(buffer);
  }

  void retire_tls_endpoint(TlsEndpoint& ep) {
    if (ep.ssl != nullptr) {
      retired_ssl.push_back(ep.ssl);
      ep.ssl = nullptr;
    }
    ep.rbio = nullptr;
    ep.wbio = nullptr;
    ep.handshake_done = false;
    ep.socket_writing = false;
    ep.tls_closed = false;
    // write_buf is intentionally kept: a pending socket write may still
    // reference its storage until its completion callback runs.
  }

  bool create_memory_ssl(SSL_CTX* ctx, bool server, TlsEndpoint* ep,
                         std::string* error) {
    if (ctx == nullptr || ep == nullptr) {
      if (error) *error = "TLS context is unavailable";
      return false;
    }
    ERR_clear_error();
    SSL* ssl = SSL_new(ctx);
    if (ssl == nullptr) {
      if (error) *error = "could not create the TLS session: " + ssl_error_detail();
      return false;
    }
    BIO* rbio = BIO_new(BIO_s_mem());
    BIO* wbio = BIO_new(BIO_s_mem());
    if (rbio == nullptr || wbio == nullptr) {
      BIO_free(rbio);
      BIO_free(wbio);
      SSL_free(ssl);
      if (error) *error = "could not allocate the TLS buffers";
      return false;
    }
    // An empty memory BIO must look like "retry", not EOF, to OpenSSL.
    BIO_set_mem_eof_return(rbio, -1);
    SSL_set_bio(ssl, rbio, wbio);
    if (server) {
      SSL_set_accept_state(ssl);
    } else {
      SSL_set_connect_state(ssl);
    }
    ep->ssl = ssl;
    ep->rbio = rbio;
    ep->wbio = wbio;
    ep->handshake_done = false;
    ep->socket_writing = false;
    ep->tls_closed = false;
    return true;
  }

  void reset_forward_timer(const std::shared_ptr<ForwardSession>& fs,
                           std::int64_t timeout_ms) {
    if (!fs || fs->connect_timer == nullptr) return;
    uv_timer_stop(fs->connect_timer);
    uv_timer_start(fs->connect_timer, &Impl::forward_connect_timer_cb,
                   static_cast<std::uint64_t>(timeout_ms), 0);
  }

  static void tls_upstream_write_cb(uv_write_t* req, int status) {
    auto* ctx = static_cast<ForwardUpstreamCtx*>(req->data);
    if (ctx == nullptr || ctx->impl == nullptr || !ctx->session) return;
    ctx->impl->on_tls_socket_write(ctx->session, true, status);
  }

  void flush_tls_output(const std::shared_ptr<ForwardSession>& fs,
                        bool to_upstream) {
    if (!fs || fs->closed) return;
    TlsEndpoint& ep = to_upstream ? fs->upstream_tls : fs->client_tls;
    if (ep.ssl == nullptr || ep.wbio == nullptr || ep.socket_writing) return;
    if (BIO_ctrl_pending(ep.wbio) <= 0) return;
    if (to_upstream) {
      if (fs->upstream_handle == nullptr || fs->upstream_ctx == nullptr) return;
    } else if (fs->client == nullptr) {
      return;
    }
    char buffer[65536];
    const int n = BIO_read(ep.wbio, buffer, static_cast<int>(sizeof(buffer)));
    if (n <= 0) return;
    ep.write_buf.assign(buffer, static_cast<std::size_t>(n));
    ep.socket_writing = true;
    int rc = 0;
    if (to_upstream) {
      uv_buf_t out = uv_buf_init(const_cast<char*>(ep.write_buf.data()),
                                 static_cast<unsigned int>(ep.write_buf.size()));
      fs->upstream_ctx->write_req.data = fs->upstream_ctx;
      rc = uv_write(&fs->upstream_ctx->write_req,
                    reinterpret_cast<uv_stream_t*>(fs->upstream_handle), &out, 1,
                    &Impl::tls_upstream_write_cb);
    } else {
      rc = fs->client->write(
          ep.write_buf.data(), ep.write_buf.size(),
          [this, fs](int status) { on_tls_socket_write(fs, false, status); });
    }
    if (rc != 0) {
      ep.socket_writing = false;
      ep.write_buf.clear();
      finish_forward_session(fs,
                             std::string("tls write failed: ") + uv_error_string(rc),
                             "write failed");
    }
  }

  void encrypt_tls_current(const std::shared_ptr<ForwardSession>& fs,
                           bool to_upstream) {
    if (!fs || fs->closed) return;
    ForwardWriteQueue& queue = to_upstream ? fs->c2s : fs->s2c;
    TlsEndpoint& ep = to_upstream ? fs->upstream_tls : fs->client_tls;
    if (!queue.writing || ep.ssl == nullptr || !ep.handshake_done) return;
    while (queue.current_offset < queue.current.size()) {
      ERR_clear_error();
      const int n = SSL_write(
          ep.ssl, queue.current.data() + queue.current_offset,
          static_cast<int>(queue.current.size() - queue.current_offset));
      if (n > 0) {
        queue.current_offset += static_cast<std::size_t>(n);
        continue;
      }
      const int err = SSL_get_error(ep.ssl, n);
      if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        flush_tls_output(fs, to_upstream);
        return;
      }
      const std::string detail = ssl_error_detail();
      finish_forward_session(
          fs,
          std::string(to_upstream ? "upstream tls write failed: "
                                  : "client tls write failed: ") +
              detail,
          "write failed");
      return;
    }
    flush_tls_output(fs, to_upstream);
    if (fs->closed) return;
    if (!ep.socket_writing &&
        (ep.wbio == nullptr || BIO_ctrl_pending(ep.wbio) == 0)) {
      const std::size_t size = queue.current.size();
      queue.writing = false;
      queue.current.clear();
      queue.current_offset = 0;
      if (queue.pending_bytes >= size) {
        queue.pending_bytes -= size;
      } else {
        queue.pending_bytes = 0;
      }
      update_forward_queue_stats(fs);
      pump_tls_forward_write(fs, to_upstream);
    }
  }

  void pump_tls_forward_write(const std::shared_ptr<ForwardSession>& fs,
                              bool to_upstream) {
    if (!fs || fs->closed) return;
    ForwardWriteQueue& queue = to_upstream ? fs->c2s : fs->s2c;
    if (queue.writing || queue.items.empty()) return;
    TlsEndpoint& ep = to_upstream ? fs->upstream_tls : fs->client_tls;
    if (ep.ssl == nullptr || !ep.handshake_done) return;
    if (ep.socket_writing ||
        (ep.wbio != nullptr && BIO_ctrl_pending(ep.wbio) > 0)) {
      flush_tls_output(fs, to_upstream);
      return;
    }
    if (to_upstream) {
      if (!fs->upstream_connected || fs->upstream_handle == nullptr ||
          fs->upstream_ctx == nullptr) {
        return;
      }
    } else if (fs->client == nullptr) {
      return;
    }
    queue.current = std::move(queue.items.front());
    queue.items.pop_front();
    queue.current_offset = 0;
    queue.writing = true;
    update_forward_queue_stats(fs);
    encrypt_tls_current(fs, to_upstream);
  }

  void on_tls_socket_write(const std::shared_ptr<ForwardSession>& fs,
                           bool to_upstream, int status) {
    if (!fs || fs->closed) return;
    TlsEndpoint& ep = to_upstream ? fs->upstream_tls : fs->client_tls;
    ep.socket_writing = false;
    ep.write_buf.clear();
    if (status != 0) {
      finish_forward_session(
          fs,
          std::string(to_upstream ? "upstream tls write failed: "
                                  : "client tls write failed: ") +
              uv_error_string(status),
          "write failed");
      return;
    }
    if (ep.wbio != nullptr && BIO_ctrl_pending(ep.wbio) > 0) {
      flush_tls_output(fs, to_upstream);
      if (fs->closed) return;
      if (ep.socket_writing) return;
    }
    if (!ep.handshake_done) {
      if (ep.wbio != nullptr && BIO_ctrl_pending(ep.wbio) == 0) {
        if (to_upstream) {
          drive_upstream_tls(fs);
        } else {
          drive_client_tls(fs);
        }
      }
      return;
    }
    ForwardWriteQueue& queue = to_upstream ? fs->c2s : fs->s2c;
    if (!queue.writing) {
      pump_tls_forward_write(fs, to_upstream);
      return;
    }
    if (queue.current_offset < queue.current.size()) {
      encrypt_tls_current(fs, to_upstream);
      return;
    }
    if (ep.wbio != nullptr && BIO_ctrl_pending(ep.wbio) > 0) {
      flush_tls_output(fs, to_upstream);
      return;
    }
    const std::size_t size = queue.current.size();
    queue.writing = false;
    queue.current.clear();
    queue.current_offset = 0;
    if (queue.pending_bytes >= size) {
      queue.pending_bytes -= size;
    } else {
      queue.pending_bytes = 0;
    }
    update_forward_queue_stats(fs);
    pump_tls_forward_write(fs, to_upstream);
  }

  void on_tls_plaintext(const std::shared_ptr<ForwardSession>& fs,
                        bool from_client, const std::string& bytes) {
    if (!fs || fs->closed || bytes.empty()) return;
    nlohmann::json traffic_event;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(fs->listener_id);
      if (listener) {
        auto it = listener->sessions.find(fs->session_id);
        if (it != listener->sessions.end()) {
          Accepted& session = *it->second;
          if (from_client) {
            session.received_bytes += bytes.size();
            listener->received_bytes += bytes.size();
            accepted_event_locked(
                session, {{"type", "recv"}, {"payload", bytes_json(bytes)}});
            traffic_event = listener->traffic.add_event(fs->session_id, "c2s", bytes);
          } else {
            session.sent_bytes += bytes.size();
            listener->sent_bytes += bytes.size();
            accepted_event_locked(
                session, {{"type", "send"}, {"payload", bytes_json(bytes)}});
            traffic_event = listener->traffic.add_event(fs->session_id, "s2c", bytes);
          }
        }
      }
    }
    emit_traffic_event(fs->listener_id, traffic_event);
    if (fs->intercept_mysql) {
      feed_mysql_side(fs, from_client, bytes);
    } else if (from_client) {
      sniff_https_c2s(fs, bytes);
    } else {
      sniff_https_s2c(fs, bytes);
    }
    enqueue_forward_write(fs, from_client, bytes);
  }

  void drive_client_tls(const std::shared_ptr<ForwardSession>& fs) {
    if (!fs || fs->closed) return;
    TlsEndpoint& ep = fs->client_tls;
    if (ep.ssl == nullptr) return;
    if (!ep.handshake_done) {
      ERR_clear_error();
      const int rc = SSL_do_handshake(ep.ssl);
      if (rc == 1) {
        ep.handshake_done = true;
        emit_tls_ready(fs);
        flush_tls_output(fs, false);
        if (fs->closed) return;
        if (fs->phase == ForwardSession::TlsPhase::ClientHandshake) {
          fs->phase = ForwardSession::TlsPhase::UpstreamConnect;
          reset_forward_timer(fs, kForwardConnectTimeoutMs);
          begin_upstream_resolve(fs);
          if (fs->closed) return;
        } else if (fs->phase == ForwardSession::TlsPhase::MysqlTlsHandshake &&
                   fs->upstream_tls.handshake_done) {
          fs->phase = ForwardSession::TlsPhase::Ready;
          close_forward_timer(fs);
        }
        pump_tls_forward_write(fs, true);
        pump_tls_forward_write(fs, false);
      } else {
        const int err = SSL_get_error(ep.ssl, rc);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
          flush_tls_output(fs, false);
          return;
        }
        const std::string detail = ssl_error_detail();
        finish_forward_session(fs, "client tls handshake failed: " + detail,
                               "tls handshake failed");
        return;
      }
    }
    if (fs->closed) return;
    char buffer[65536];
    for (;;) {
      if (fs->closed) return;
      ERR_clear_error();
      const int n = SSL_read(ep.ssl, buffer, static_cast<int>(sizeof(buffer)));
      if (n > 0) {
        on_tls_plaintext(fs, true,
                         std::string(buffer, static_cast<std::size_t>(n)));
        continue;
      }
      const int err = SSL_get_error(ep.ssl, n);
      if (err == SSL_ERROR_WANT_READ) break;
      if (err == SSL_ERROR_WANT_WRITE) {
        flush_tls_output(fs, false);
        break;
      }
      if (err == SSL_ERROR_ZERO_RETURN) {
        ep.tls_closed = true;
        flush_tls_output(fs, false);
        finish_forward_session(fs, "", "peer closed");
        return;
      }
      if (err == SSL_ERROR_SYSCALL) {
        const unsigned long code = ERR_get_error();
        if (code == 0) {
          ep.tls_closed = true;
          flush_tls_output(fs, false);
          finish_forward_session(fs, "", "peer closed", false);
          return;
        }
        char detail[256] = {0};
        ERR_error_string_n(code, detail, sizeof(detail));
        finish_forward_session(fs, std::string("client tls read failed: ") + detail,
                               "tls read failed");
        return;
      }
      const std::string detail = ssl_error_detail();
      finish_forward_session(fs, "client tls read failed: " + detail,
                             "tls read failed");
      return;
    }
    flush_tls_output(fs, false);
  }

  void drive_upstream_tls(const std::shared_ptr<ForwardSession>& fs) {
    if (!fs || fs->closed) return;
    TlsEndpoint& ep = fs->upstream_tls;
    if (ep.ssl == nullptr) return;
    if (!ep.handshake_done) {
      ERR_clear_error();
      const int rc = SSL_do_handshake(ep.ssl);
      if (rc == 1) {
        ep.handshake_done = true;
        if (fs->phase == ForwardSession::TlsPhase::UpstreamHandshake) {
          fs->phase = ForwardSession::TlsPhase::Ready;
          close_forward_timer(fs);
        } else if (fs->phase == ForwardSession::TlsPhase::MysqlTlsHandshake &&
                   fs->client_tls.handshake_done) {
          fs->phase = ForwardSession::TlsPhase::Ready;
          close_forward_timer(fs);
        }
        flush_tls_output(fs, true);
        if (fs->closed) return;
        pump_tls_forward_write(fs, true);
        pump_tls_forward_write(fs, false);
      } else {
        const int err = SSL_get_error(ep.ssl, rc);
        if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
          flush_tls_output(fs, true);
          return;
        }
        const std::string detail = ssl_error_detail();
        finish_forward_session(fs,
                               "upstream tls handshake failed: " + detail,
                               "upstream tls handshake failed");
        return;
      }
    }
    if (fs->closed) return;
    char buffer[65536];
    for (;;) {
      if (fs->closed) return;
      ERR_clear_error();
      const int n = SSL_read(ep.ssl, buffer, static_cast<int>(sizeof(buffer)));
      if (n > 0) {
        on_tls_plaintext(fs, false,
                         std::string(buffer, static_cast<std::size_t>(n)));
        continue;
      }
      const int err = SSL_get_error(ep.ssl, n);
      if (err == SSL_ERROR_WANT_READ) break;
      if (err == SSL_ERROR_WANT_WRITE) {
        flush_tls_output(fs, true);
        break;
      }
      if (err == SSL_ERROR_ZERO_RETURN) {
        ep.tls_closed = true;
        flush_tls_output(fs, true);
        finish_forward_session(fs, "", "upstream closed");
        return;
      }
      if (err == SSL_ERROR_SYSCALL) {
        const unsigned long code = ERR_get_error();
        if (code == 0) {
          ep.tls_closed = true;
          flush_tls_output(fs, true);
          finish_forward_session(fs, "", "upstream closed");
          return;
        }
        char detail[256] = {0};
        ERR_error_string_n(code, detail, sizeof(detail));
        finish_forward_session(fs, std::string("upstream tls read failed: ") + detail,
                               "upstream tls read failed");
        return;
      }
      const std::string detail = ssl_error_detail();
      finish_forward_session(fs, "upstream tls read failed: " + detail,
                             "upstream tls read failed");
      return;
    }
    flush_tls_output(fs, true);
  }

  void on_tls_ciphertext(const std::shared_ptr<ForwardSession>& fs,
                         bool from_client, const std::string& bytes) {
    if (!fs || fs->closed || bytes.empty()) return;
    if (from_client && !fs->client_hello_done) {
      fs->client_hello.feed(bytes.data(), bytes.size());
      if (fs->client_hello.status() == TlsClientHelloParser::Status::Parsed) {
        fs->client_sni = fs->client_hello.result().sni;
        fs->client_hello_done = true;
      } else if (fs->client_hello.done()) {
        fs->client_hello_done = true;
      }
    }
    TlsEndpoint& ep = from_client ? fs->client_tls : fs->upstream_tls;
    if (ep.ssl == nullptr || ep.rbio == nullptr) return;
    ERR_clear_error();
    const int written =
        BIO_write(ep.rbio, bytes.data(), static_cast<int>(bytes.size()));
    if (written <= 0) {
      finish_forward_session(fs, "tls input failed", "tls read failed");
      return;
    }
    if (from_client) {
      drive_client_tls(fs);
    } else {
      drive_upstream_tls(fs);
    }
    if (fs->closed) return;
    // Retry an SSL_write that previously asked for more input on this side.
    if (from_client) {
      if (fs->s2c.writing) encrypt_tls_current(fs, false);
    } else {
      if (fs->c2s.writing) encrypt_tls_current(fs, true);
    }
  }

  static void forward_tcp_write_cb(uv_write_t* req, int status) {
    auto* ctx = static_cast<ForwardUpstreamCtx*>(req->data);
    if (ctx == nullptr || ctx->impl == nullptr || !ctx->session) return;
    ctx->impl->on_forward_write(ctx->session, true, status);
  }

  void on_forward_write(const std::shared_ptr<ForwardSession>& fs,
                        bool to_upstream, int status) {
    if (!fs) return;
    ForwardWriteQueue& queue = to_upstream ? fs->c2s : fs->s2c;
    const std::size_t size = queue.current.size();
    queue.writing = false;
    queue.current.clear();
    queue.current_offset = 0;
    if (queue.pending_bytes >= size) {
      queue.pending_bytes -= size;
    } else {
      queue.pending_bytes = 0;
    }
    if (fs->closed) return;
    if (status != 0) {
      finish_forward_session(fs, "write failed: " + uv_error_string(status),
                             "write failed");
      return;
    }
    update_forward_queue_stats(fs);
    pump_forward_write(fs, to_upstream);
  }

  void enqueue_forward_write(const std::shared_ptr<ForwardSession>& fs,
                             bool to_upstream, std::string bytes) {
    if (!fs || fs->closed) return;
    const std::size_t pending = fs->c2s.pending_bytes + fs->s2c.pending_bytes;
    if (pending + bytes.size() > kMaxQueuedBytes) {
      finish_forward_session(fs, "forward buffer limit exceeded", "buffer overflow");
      return;
    }
    ForwardWriteQueue& queue = to_upstream ? fs->c2s : fs->s2c;
    queue.pending_bytes += bytes.size();
    queue.items.push_back(std::move(bytes));
    update_forward_queue_stats(fs);
    pump_forward_write(fs, to_upstream);
  }

  void finish_forward_session(const std::shared_ptr<ForwardSession>& fs,
                              const std::string& error_message,
                              const std::string& reason,
                              bool close_client = true) {
    if (!fs || fs->closed) return;
    fs->closed = true;
    fs->phase = ForwardSession::TlsPhase::None;
    if (fs->resp_parser && !fs->resp_failed) {
      fs->resp_parser->finish();
      process_http_messages(fs, false, *fs->resp_parser);
    }
    if (fs->req_parser && !fs->req_failed) {
      fs->req_parser->finish();
    }
    fs->tracker.clear();
    close_forward_timer(fs);
    if (fs->resolve_req != nullptr) {
      uv_cancel(reinterpret_cast<uv_req_t*>(fs->resolve_req));
      fs->resolve_req = nullptr;
      fs->resolve_ctx = nullptr;
    }
    retire_tls_endpoint(fs->client_tls);
    retire_tls_endpoint(fs->upstream_tls);
    close_forward_upstream(fs);
    if (fs->client != nullptr) {
      uvcpp::uvcpp_tcp_client* client = fs->client;
      fs->client = nullptr;
      if (close_client) client->close();
    }
    fs->c2s.items.clear();
    fs->c2s.current.clear();
    fs->c2s.current_offset = 0;
    fs->c2s.pending_bytes = 0;
    fs->s2c.items.clear();
    fs->s2c.current.clear();
    fs->s2c.current_offset = 0;
    fs->s2c.pending_bytes = 0;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(fs->listener_id);
      if (listener) {
        auto it = listener->sessions.find(fs->session_id);
        if (it != listener->sessions.end()) {
          Accepted& session = *it->second;
          session.queued_bytes = 0;
          session.forward_queued_writes = 0;
          if (!error_message.empty()) {
            if (session.state != "error") {
              session.state = "error";
              session.error = error_message;
              session.closed_at = now_iso8601();
              accepted_event_locked(session,
                                    {{"type", "error"}, {"error", error_message}});
              listener_event_locked(*listener,
                                    {{"type", "session-closed"},
                                     {"sessionId", session.id}});
            }
          } else if (session.state != "closed" && session.state != "error") {
            session.state = "closed";
            session.closed_at = now_iso8601();
            accepted_event_locked(session,
                                  {{"type", "closed"}, {"reason", reason}});
            listener_event_locked(*listener,
                                  {{"type", "session-closed"},
                                   {"sessionId", session.id}});
          }
        }
      }
    }
    const auto it = forward_sessions.find(fs->session_id);
    if (it != forward_sessions.end() && it->second == fs) {
      forward_sessions.erase(it);
    }
  }

  void close_forward_upstream(const std::shared_ptr<ForwardSession>& fs) {
    if (!fs || fs->upstream_handle == nullptr) return;
    uv_tcp_t* handle = fs->upstream_handle;
    fs->upstream_handle = nullptr;
    fs->upstream_ctx = nullptr;
    if (fs->upstream_connected) {
      uv_read_stop(reinterpret_cast<uv_stream_t*>(handle));
    }
    uv_close(reinterpret_cast<uv_handle_t*>(handle), [](uv_handle_t* h) {
      auto* ctx = static_cast<ForwardUpstreamCtx*>(h->data);
      delete ctx;
      delete reinterpret_cast<uv_tcp_t*>(h);
    });
  }

  void on_upstream_connect(const std::shared_ptr<ForwardSession>& fs, int status) {
    if (!fs || fs->closed) return;
    if (status != 0) {
      finish_forward_session(fs, "upstream connect failed: " + uv_error_string(status),
                             "upstream connect failed");
      return;
    }
    fs->upstream_connected = true;
    if (!fs->intercept_https && !fs->intercept_mysql) {
      close_forward_timer(fs);
    }
    if (fs->upstream_handle == nullptr) {
      finish_forward_session(fs, "upstream connection is unavailable",
                             "upstream connection is unavailable");
      return;
    }
    if (fs->intercept_https) {
      std::string tls_error;
      if (!create_memory_ssl(fs->upstream_ctx_ssl, false, &fs->upstream_tls,
                             &tls_error)) {
        finish_forward_session(fs,
                               "upstream tls setup failed: " +
                                   (tls_error.empty() ? std::string("TLS context unavailable")
                                                      : tls_error),
                               "upstream tls setup failed");
        return;
      }
      struct sockaddr_in addr4;
      struct sockaddr_in6 addr6;
      const bool is_ip = uv_ip4_addr(fs->forward_host.c_str(), 0, &addr4) == 0 ||
                         uv_ip6_addr(fs->forward_host.c_str(), 0, &addr6) == 0;
      if (!is_ip && !fs->forward_host.empty()) {
        SSL_set_tlsext_host_name(fs->upstream_tls.ssl, fs->forward_host.c_str());
      }
      const int tls_read_rc = uv_read_start(
          reinterpret_cast<uv_stream_t*>(fs->upstream_handle),
          &Impl::udp_alloc_cb, &Impl::forward_tcp_read_cb);
      if (tls_read_rc != 0) {
        finish_forward_session(
            fs, "upstream read start failed: " + uv_error_string(tls_read_rc),
            "upstream read start failed");
        return;
      }
      fs->phase = ForwardSession::TlsPhase::UpstreamHandshake;
      reset_forward_timer(fs, kTlsHandshakeTimeoutMs);
      drive_upstream_tls(fs);
      return;
    }
    const int rc = uv_read_start(reinterpret_cast<uv_stream_t*>(fs->upstream_handle),
                                 &Impl::udp_alloc_cb, &Impl::forward_tcp_read_cb);
    if (rc != 0) {
      finish_forward_session(fs, "upstream read start failed: " + uv_error_string(rc),
                             "upstream read start failed");
      return;
    }
    if (fs->intercept_mysql) {
      fs->phase = ForwardSession::TlsPhase::MysqlWaitGreeting;
      reset_forward_timer(fs, kTlsHandshakeTimeoutMs);
      return;
    }
    pump_forward_write(fs, true);
  }

  static void forward_tcp_connect_cb(uv_connect_t* req, int status) {
    auto* ctx = static_cast<ForwardUpstreamCtx*>(req->data);
    if (ctx == nullptr || ctx->impl == nullptr || !ctx->session) return;
    ctx->impl->on_upstream_connect(ctx->session, status);
  }

  static void forward_tcp_read_cb(uv_stream_t* stream, ssize_t nread,
                                  const uv_buf_t* buf) {
    auto* ctx = static_cast<ForwardUpstreamCtx*>(stream->data);
    if (ctx != nullptr && ctx->impl != nullptr && ctx->session) {
      if (nread > 0 && buf != nullptr && buf->base != nullptr) {
        std::string bytes(buf->base, static_cast<std::size_t>(nread));
        ctx->impl->on_upstream_data(ctx->session, bytes);
      } else if (nread < 0) {
        ctx->impl->on_upstream_end(ctx->session, static_cast<int>(nread));
      }
    }
    if (buf != nullptr && buf->base != nullptr) std::free(buf->base);
  }

  void on_upstream_data(const std::shared_ptr<ForwardSession>& fs,
                        const std::string& bytes) {
    if (!fs || fs->closed || bytes.empty()) return;
    if (fs->intercept_mysql && !fs->mysql_tls_active && !fs->mysql_plain) {
      if (fs->phase != ForwardSession::TlsPhase::MysqlWaitGreeting) return;
      fs->mysql_upstream_raw.append(bytes);
      MysqlPacket packet;
      std::string raw_packet;
      const auto status = extract_mysql_packet(&fs->mysql_upstream_raw, &packet,
                                               &raw_packet, kMaxSniffPendingBytes);
      if (status == MysqlExtractStatus::Error) {
        finish_forward_session(fs, "mysql greeting packet is invalid",
                               "mysql handshake failed");
        return;
      }
      if (status == MysqlExtractStatus::Packet) {
        if (!looks_like_mysql_greeting(packet.payload)) {
          finish_forward_session(fs, "upstream did not send a MySQL greeting",
                                 "mysql handshake failed");
          return;
        }
        fs->mysql_upstream_raw.clear();
        record_mysql_raw_traffic(fs, false, raw_packet);
        if (fs->sniff) {
          begin_mysql_sniff(fs, "mysql-tls");
          feed_mysql_side(fs, false, raw_packet);
        }
        write_mysql_greeting_to_client(fs, raw_packet);
        if (fs->closed) return;
        fs->phase = ForwardSession::TlsPhase::MysqlWaitClient;
        reset_forward_timer(fs, kTlsHandshakeTimeoutMs);
        process_mysql_client_buffer(fs);
      }
      return;
    }
    if (fs->intercept_mysql && fs->mysql_tls_active) {
      on_tls_ciphertext(fs, false, bytes);
      return;
    }
    if (fs->intercept_https) {
      on_tls_ciphertext(fs, false, bytes);
      return;
    }
    nlohmann::json traffic_event;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(fs->listener_id);
      if (listener) {
        auto it = listener->sessions.find(fs->session_id);
        if (it != listener->sessions.end()) {
          it->second->sent_bytes += bytes.size();
          listener->sent_bytes += bytes.size();
          accepted_event_locked(*it->second,
                                {{"type", "send"}, {"payload", bytes_json(bytes)}});
          traffic_event = listener->traffic.add_event(fs->session_id, "s2c", bytes);
        }
      }
    }
    emit_traffic_event(fs->listener_id, traffic_event);
    if (fs->mysql_plain) {
      feed_mysql_side(fs, false, bytes);
    } else {
      sniff_s2c(fs, bytes);
    }
    enqueue_forward_write(fs, false, bytes);
  }

  void on_upstream_end(const std::shared_ptr<ForwardSession>& fs, int status) {
    if (!fs || fs->closed) return;
    if (fs->intercept_mysql && status == UV_EOF) {
      if (fs->phase == ForwardSession::TlsPhase::MysqlWaitGreeting) {
        finish_forward_session(fs, "upstream closed before mysql greeting",
                               "upstream closed");
        return;
      }
      if (fs->upstream_tls.ssl != nullptr && !fs->upstream_tls.handshake_done &&
          !fs->mysql_plain) {
        finish_forward_session(fs, "upstream tls handshake failed: connection closed",
                               "upstream tls handshake failed");
        return;
      }
    }
    if (fs->intercept_https && status == UV_EOF &&
        !fs->upstream_tls.handshake_done) {
      finish_forward_session(fs, "upstream tls handshake failed: connection closed",
                             "upstream tls handshake failed");
      return;
    }
    if (status == UV_EOF) {
      finish_forward_session(fs, "", "upstream closed");
    } else {
      finish_forward_session(fs, "upstream read failed: " + uv_error_string(status),
                             "upstream read failed");
    }
  }

  static void forward_connect_timer_cb(uv_timer_t* handle) {
    auto* ctx = static_cast<ConnectTimerCtx*>(handle->data);
    if (ctx == nullptr || ctx->impl == nullptr || !ctx->session) return;
    auto fs = ctx->session;
    if (fs->closed) return;
    if (fs->intercept_https || fs->intercept_mysql) {
      switch (fs->phase) {
        case ForwardSession::TlsPhase::ClientHandshake:
          ctx->impl->finish_forward_session(fs, "client tls handshake timed out",
                                            "tls handshake timed out");
          break;
        case ForwardSession::TlsPhase::UpstreamConnect:
          ctx->impl->finish_forward_session(fs, "upstream connect timed out",
                                            "upstream connect timed out");
          break;
        case ForwardSession::TlsPhase::UpstreamHandshake:
          ctx->impl->finish_forward_session(
              fs,
              std::string(fs->intercept_mysql ? "mysql tls handshake timed out"
                                              : "upstream tls handshake timed out"),
              fs->intercept_mysql ? "tls handshake timed out"
                                  : "upstream tls handshake failed");
          break;
        case ForwardSession::TlsPhase::MysqlWaitGreeting:
          ctx->impl->finish_forward_session(fs, "mysql greeting timed out",
                                            "mysql handshake timed out");
          break;
        case ForwardSession::TlsPhase::MysqlWaitClient:
          ctx->impl->finish_forward_session(fs, "mysql client response timed out",
                                            "mysql handshake timed out");
          break;
        case ForwardSession::TlsPhase::MysqlTlsHandshake:
          ctx->impl->finish_forward_session(fs, "mysql tls handshake timed out",
                                            "tls handshake timed out");
          break;
        default:
          break;
      }
      return;
    }
    if (fs->upstream_connected) return;
    ctx->impl->finish_forward_session(fs, "upstream connect timed out",
                                      "upstream connect timed out");
  }

  void connect_upstream(const std::shared_ptr<ForwardSession>& fs,
                        const struct sockaddr_storage& addr) {
    if (!fs || fs->closed) return;
    auto* handle = new uv_tcp_t();
    auto* ctx = new ForwardUpstreamCtx();
    ctx->impl = this;
    ctx->session = fs;
    ctx->connect_req.data = ctx;
    ctx->write_req.data = ctx;
    handle->data = ctx;
    int rc = uv_tcp_init(loop_uv(), handle);
    if (rc == 0) {
      fs->upstream_handle = handle;
      fs->upstream_ctx = ctx;
      rc = uv_tcp_connect(&ctx->connect_req, handle,
                          reinterpret_cast<const struct sockaddr*>(&addr),
                          &Impl::forward_tcp_connect_cb);
    }
    if (rc != 0) {
      if (fs->upstream_handle == handle) {
        fs->upstream_handle = nullptr;
        fs->upstream_ctx = nullptr;
        uv_close(reinterpret_cast<uv_handle_t*>(handle), [](uv_handle_t* h) {
          auto* close_ctx = static_cast<ForwardUpstreamCtx*>(h->data);
          delete close_ctx;
          delete reinterpret_cast<uv_tcp_t*>(h);
        });
      } else {
        delete ctx;
        delete handle;
      }
      finish_forward_session(fs, "upstream connect failed: " + uv_error_string(rc),
                             "upstream connect failed");
    }
  }

  static void forward_resolve_cb(uv_getaddrinfo_t* req, int status,
                                 struct addrinfo* res) {
    auto* ctx = static_cast<ResolveCtx*>(req->data);
    if (ctx == nullptr) return;
    auto fs = ctx->session;
    Impl* impl = ctx->impl;
    if (fs && fs->resolve_req == req) {
      fs->resolve_req = nullptr;
      fs->resolve_ctx = nullptr;
    }
    struct sockaddr_storage addr;
    std::memset(&addr, 0, sizeof(addr));
    int addr_len = 0;
    bool ok = false;
    if (status == 0 && res != nullptr) {
      addr_len = static_cast<int>(res->ai_addrlen);
      if (addr_len > 0 && static_cast<std::size_t>(addr_len) <= sizeof(addr)) {
        std::memcpy(&addr, res->ai_addr, static_cast<std::size_t>(addr_len));
        ok = true;
      }
    }
    if (res != nullptr) uv_freeaddrinfo(res);
    delete ctx;
    if (!fs || fs->closed || status == UV_ECANCELED) return;
    if (!ok) {
      impl->finish_forward_session(fs, "upstream resolve failed: " + uv_error_string(status),
                                   "upstream resolve failed");
      return;
    }
    impl->connect_upstream(fs, addr);
  }

  void begin_upstream_resolve(const std::shared_ptr<ForwardSession>& fs) {
    if (!fs || fs->closed) return;
    auto* ctx = new ResolveCtx();
    ctx->impl = this;
    ctx->session = fs;
    ctx->req.data = ctx;
    fs->resolve_ctx = ctx;
    fs->resolve_req = &ctx->req;
    struct addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    const std::string port_text = std::to_string(fs->forward_port);
    const int rc = uv_getaddrinfo(loop_uv(), &ctx->req, &Impl::forward_resolve_cb,
                                  fs->forward_host.c_str(), port_text.c_str(), &hints);
    if (rc != 0) {
      fs->resolve_req = nullptr;
      fs->resolve_ctx = nullptr;
      delete ctx;
      finish_forward_session(fs, "upstream resolve failed: " + uv_error_string(rc),
                             "upstream resolve failed");
    }
  }

  void start_forward(const std::string& listener_id, const std::string& session_id,
                     uvcpp::uvcpp_tcp_client* client, const std::string& forward_host,
                     int forward_port, const std::string& fallback_host, bool sniff,
                     bool intercept_https = false, SSL_CTX* server_ctx = nullptr,
                     SSL_CTX* upstream_tls_ctx = nullptr,
                     bool intercept_mysql = false) {
    auto fs = std::make_shared<ForwardSession>();
    fs->listener_id = listener_id;
    fs->session_id = session_id;
    fs->client = client;
    fs->forward_host = forward_host;
    fs->forward_port = forward_port;
    fs->fallback_host = fallback_host;
    fs->sniff = sniff;
    fs->intercept_https = intercept_https;
    fs->intercept_mysql = intercept_mysql;
    fs->server_ctx = server_ctx;
    fs->upstream_ctx_ssl = upstream_tls_ctx;
    forward_sessions[session_id] = fs;

    auto* timer = new uv_timer_t();
    auto* timer_ctx = new ConnectTimerCtx{this, fs};
    timer->data = timer_ctx;
    if (uv_timer_init(loop_uv(), timer) != 0) {
      delete timer_ctx;
      delete timer;
      finish_forward_session(fs, "could not initialize the upstream connect timer",
                             "timer init failed");
      return;
    }
    fs->connect_timer = timer;
    if (intercept_mysql) {
      fs->phase = ForwardSession::TlsPhase::UpstreamConnect;
      uv_timer_start(timer, &Impl::forward_connect_timer_cb,
                     static_cast<std::uint64_t>(kForwardConnectTimeoutMs), 0);
      begin_upstream_resolve(fs);
      return;
    }
    if (intercept_https) {
      fs->phase = ForwardSession::TlsPhase::ClientHandshake;
      uv_timer_start(timer, &Impl::forward_connect_timer_cb,
                     static_cast<std::uint64_t>(kTlsHandshakeTimeoutMs), 0);
      std::string tls_error;
      if (!create_memory_ssl(server_ctx, true, &fs->client_tls, &tls_error)) {
        finish_forward_session(
            fs,
            "client tls setup failed: " +
                (tls_error.empty() ? std::string("TLS context unavailable")
                                   : tls_error),
            "tls setup failed");
        return;
      }
      return;
    }
    uv_timer_start(timer, &Impl::forward_connect_timer_cb,
                   static_cast<std::uint64_t>(kForwardConnectTimeoutMs), 0);
    begin_upstream_resolve(fs);
  }

  void on_forward_client_read(const std::shared_ptr<ForwardSession>& fs,
                              const uvcpp::net_read_result& result) {
    if (!fs || fs->closed) return;
    if (result.event == uvcpp::net_read_event::DATA) {
      if (result.data == nullptr || result.size == 0) return;
      const std::string bytes(result.data, result.size);
      if (fs->intercept_mysql) {
        handle_mysql_client_data(fs, bytes);
        return;
      }
      if (fs->intercept_https) {
        on_tls_ciphertext(fs, true, bytes);
        return;
      }
      nlohmann::json traffic_event;
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        auto listener = listener_locked(fs->listener_id);
        if (listener) {
          auto it = listener->sessions.find(fs->session_id);
          if (it != listener->sessions.end()) {
            it->second->received_bytes += bytes.size();
            listener->received_bytes += bytes.size();
            accepted_event_locked(*it->second,
                                  {{"type", "recv"}, {"payload", bytes_json(bytes)}});
            traffic_event = listener->traffic.add_event(fs->session_id, "c2s", bytes);
          }
        }
      }
      emit_traffic_event(fs->listener_id, traffic_event);
      if (fs->mysql_plain) {
        feed_mysql_side(fs, true, bytes);
      } else {
        sniff_c2s(fs, bytes);
      }
      enqueue_forward_write(fs, true, bytes);
      return;
    }
    if (result.event == uvcpp::net_read_event::PEER_CLOSED) {
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        auto listener = listener_locked(fs->listener_id);
        if (listener) {
          auto it = listener->sessions.find(fs->session_id);
          if (it != listener->sessions.end()) {
            Accepted& session = *it->second;
            session.state = result.fin ? "closed" : "error";
            if (!result.fin) session.error = "peer reset the connection";
            session.closed_at = now_iso8601();
            accepted_event_locked(session, {{"type", "peer-closed"}, {"fin", result.fin}});
            listener_event_locked(*listener,
                                  {{"type", "session-closed"}, {"sessionId", session.id}});
          }
        }
      }
      finish_forward_session(fs, "", result.fin ? "peer closed" : "peer reset", false);
      return;
    }
    finish_forward_session(fs, "read failed: " + uv_error_string(result.error),
                           "read failed", false);
  }

  // ---- UDP forwarding -----------------------------------------------------

  void on_udp_forward_sent(const std::string& listener_id, const std::string& peer,
                           bool to_client, const std::string& payload, int status) {
    std::lock_guard<std::mutex> lock(state_mutex);
    auto listener = listener_locked(listener_id);
    if (!listener) return;
    if (status != 0) {
      listener_event_locked(*listener,
                            {{"type", "error"},
                             {"error", "UDP forward send failed: " + uv_error_string(status)}});
      return;
    }
    if (to_client) {
      listener_event_locked(*listener, {{"type", "sent"},
                                        {"peer", peer},
                                        {"payload", bytes_json(payload)}});
    }
  }

  void send_udp_forward(const std::shared_ptr<UdpMapping>& mapping,
                        const std::string& payload, bool to_client) {
    if (!mapping || mapping->closed || mapping->handle == nullptr) return;
    auto* ctx = new UdpForwardSendCtx();
    ctx->impl = this;
    ctx->listener_id = mapping->listener_id;
    ctx->peer_key = mapping->peer_key;
    ctx->to_client = to_client;
    ctx->payload = payload;
    if (to_client) {
      ctx->dest = mapping->client_addr;
      ctx->dest_len = mapping->client_addr_len;
    } else {
      ctx->dest = mapping->upstream_addr;
      ctx->dest_len = mapping->upstream_addr_len;
    }
    ctx->req.data = ctx;
    uv_buf_t buf = uv_buf_init(const_cast<char*>(ctx->payload.data()),
                               static_cast<unsigned int>(ctx->payload.size()));
    const int rc = uv_udp_send(
        &ctx->req, mapping->handle, &buf, 1,
        reinterpret_cast<const struct sockaddr*>(&ctx->dest),
        [](uv_udp_send_t* req, int status) {
          auto* send = static_cast<UdpForwardSendCtx*>(req->data);
          if (send != nullptr) {
            send->impl->on_udp_forward_sent(send->listener_id, send->peer_key,
                                            send->to_client, send->payload, status);
            delete send;
          }
        });
    if (rc != 0) {
      delete ctx;
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(mapping->listener_id);
      if (listener) {
        listener_event_locked(*listener,
                              {{"type", "error"},
                               {"error", "UDP forward send failed: " + uv_error_string(rc)}});
      }
    }
  }

  void close_udp_mapping(Listener& listener, const std::string& key) {
    auto it = listener.udp_forwards.find(key);
    if (it == listener.udp_forwards.end()) return;
    auto mapping = it->second;
    listener.udp_forwards.erase(it);
    if (!mapping) return;
    mapping->closed = true;
    mapping->pending.clear();
    mapping->pending_bytes = 0;
    if (mapping->resolve_req != nullptr) {
      uv_cancel(reinterpret_cast<uv_req_t*>(mapping->resolve_req));
      mapping->resolve_req = nullptr;
      mapping->resolve_ctx = nullptr;
    }
    if (mapping->handle != nullptr) {
      uv_udp_t* handle = mapping->handle;
      mapping->handle = nullptr;
      uv_udp_recv_stop(handle);
      uv_close(reinterpret_cast<uv_handle_t*>(handle), [](uv_handle_t* h) {
        delete static_cast<UdpHandleCtx*>(h->data);
        delete reinterpret_cast<uv_udp_t*>(h);
      });
    }
  }

  void close_listener_udp_forwards(Listener& listener) {
    std::vector<std::string> keys;
    for (const auto& item : listener.udp_forwards) keys.push_back(item.first);
    for (const auto& key : keys) close_udp_mapping(listener, key);
  }

  void setup_udp_mapping_handle(const std::shared_ptr<Listener>& listener,
                                const std::shared_ptr<UdpMapping>& mapping) {
    if (!listener || !mapping || mapping->closed || mapping->handle != nullptr) return;
    auto* handle = new uv_udp_t();
    handle->data = new UdpHandleCtx{this, mapping};
    int rc = uv_udp_init(loop_uv(), handle);
    if (rc == 0) {
      struct sockaddr_storage bind_addr;
      std::memset(&bind_addr, 0, sizeof(bind_addr));
      int bind_len = 0;
      if (mapping->upstream_addr.ss_family == AF_INET) {
        auto* a = reinterpret_cast<struct sockaddr_in*>(&bind_addr);
        a->sin_family = AF_INET;
        a->sin_addr.s_addr = INADDR_ANY;
        a->sin_port = 0;
        bind_len = static_cast<int>(sizeof(*a));
      } else if (mapping->upstream_addr.ss_family == AF_INET6) {
        auto* a = reinterpret_cast<struct sockaddr_in6*>(&bind_addr);
        a->sin6_family = AF_INET6;
        a->sin6_addr = in6addr_any;
        a->sin6_port = 0;
        bind_len = static_cast<int>(sizeof(*a));
      } else {
        rc = UV_EINVAL;
      }
      if (rc == 0) {
        rc = uv_udp_bind(handle, reinterpret_cast<const struct sockaddr*>(&bind_addr), 0);
      }
    }
    if (rc == 0) {
      rc = uv_udp_recv_start(handle, &Impl::udp_alloc_cb, &Impl::udp_forward_recv_cb);
    }
    if (rc != 0) {
      uv_close(reinterpret_cast<uv_handle_t*>(handle), [](uv_handle_t* h) {
        delete static_cast<UdpHandleCtx*>(h->data);
        delete reinterpret_cast<uv_udp_t*>(h);
      });
      {
        std::lock_guard<std::mutex> lock(state_mutex);
        auto current = listener_locked(listener->config.id);
        if (current) {
          listener_event_locked(*current,
                                {{"type", "error"},
                                 {"error", "UDP forward bind failed: " + uv_error_string(rc)}});
        }
      }
      close_udp_mapping(*listener, mapping->peer_key);
      return;
    }
    mapping->handle = handle;
    auto pending = std::move(mapping->pending);
    mapping->pending.clear();
    mapping->pending_bytes = 0;
    for (const auto& payload : pending) send_udp_forward(mapping, payload, false);
  }

  static void udp_forward_resolve_cb(uv_getaddrinfo_t* req, int status,
                                     struct addrinfo* res) {
    auto* ctx = static_cast<UdpResolveCtx*>(req->data);
    if (ctx == nullptr) return;
    auto mapping = ctx->mapping;
    Impl* impl = ctx->impl;
    if (mapping && mapping->resolve_req == req) {
      mapping->resolve_req = nullptr;
      mapping->resolve_ctx = nullptr;
    }
    struct sockaddr_storage addr;
    std::memset(&addr, 0, sizeof(addr));
    int addr_len = 0;
    bool ok = false;
    if (status == 0 && res != nullptr) {
      addr_len = static_cast<int>(res->ai_addrlen);
      if (addr_len > 0 && static_cast<std::size_t>(addr_len) <= sizeof(addr)) {
        std::memcpy(&addr, res->ai_addr, static_cast<std::size_t>(addr_len));
        ok = true;
      }
    }
    if (res != nullptr) uv_freeaddrinfo(res);
    delete ctx;
    if (!mapping || mapping->closed || status == UV_ECANCELED) return;
    if (!ok) {
      std::shared_ptr<Listener> listener;
      {
        std::lock_guard<std::mutex> lock(impl->state_mutex);
        listener = impl->listener_locked(mapping->listener_id);
        if (listener) {
          impl->listener_event_locked(
              *listener,
              {{"type", "error"},
               {"error", "UDP forward resolve failed: " + uv_error_string(status)}});
        }
      }
      if (listener) impl->close_udp_mapping(*listener, mapping->peer_key);
      return;
    }
    impl->on_udp_forward_resolved(mapping, addr, addr_len);
  }

  void on_udp_forward_resolved(const std::shared_ptr<UdpMapping>& mapping,
                               const struct sockaddr_storage& addr, int addr_len) {
    std::shared_ptr<Listener> listener;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      listener = listener_locked(mapping->listener_id);
    }
    if (!listener || mapping->closed) return;
    auto it = listener->udp_forwards.find(mapping->peer_key);
    if (it == listener->udp_forwards.end() || it->second != mapping) return;
    mapping->upstream_addr = addr;
    mapping->upstream_addr_len = addr_len;
    mapping->resolved = true;
    setup_udp_mapping_handle(listener, mapping);
    if (mapping->closed) return;
    auto pending = std::move(mapping->pending);
    mapping->pending.clear();
    mapping->pending_bytes = 0;
    for (const auto& payload : pending) {
      if (mapping->handle == nullptr) break;
      send_udp_forward(mapping, payload, false);
    }
  }

  static void udp_forward_recv_cb(uv_udp_t* handle, ssize_t nread,
                                  const uv_buf_t* buf,
                                  const struct sockaddr* addr, unsigned flags) {
    auto* ctx = static_cast<UdpHandleCtx*>(handle->data);
    if (ctx != nullptr && ctx->impl != nullptr && ctx->mapping &&
        nread > 0 && addr != nullptr && buf->base != nullptr) {
      std::string bytes(buf->base, static_cast<std::size_t>(nread));
      ctx->impl->on_udp_forward_upstream(ctx->mapping, bytes,
                                         (flags & UV_UDP_PARTIAL) != 0);
    }
    if (buf != nullptr && buf->base != nullptr) std::free(buf->base);
  }

  void on_udp_forward_upstream(const std::shared_ptr<UdpMapping>& mapping,
                               const std::string& bytes, bool partial) {
    (void)partial;
    if (!mapping || mapping->closed) return;
    mapping->last_active_ms = now_ms();
    nlohmann::json traffic_event;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      auto listener = listener_locked(mapping->listener_id);
      if (!listener) return;
      listener->sent_bytes += bytes.size();
      traffic_event = listener->traffic.add_event(mapping->peer_key, "s2c", bytes);
    }
    emit_traffic_event(mapping->listener_id, traffic_event);
    send_udp_forward(mapping, bytes, true);
  }

  void forward_udp_datagram(const std::string& listener_id,
                            const std::string& peer_key,
                            const struct sockaddr* addr, int addr_len,
                            const std::string& forward_host, int forward_port,
                            const std::string& payload) {
    std::shared_ptr<Listener> listener;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      listener = listener_locked(listener_id);
    }
    if (!listener || addr == nullptr || addr_len <= 0 ||
        static_cast<std::size_t>(addr_len) > sizeof(struct sockaddr_storage)) {
      return;
    }
    auto it = listener->udp_forwards.find(peer_key);
    if (it == listener->udp_forwards.end()) {
      auto mapping = std::make_shared<UdpMapping>();
      mapping->listener_id = listener_id;
      mapping->peer_key = peer_key;
      mapping->forward_host = forward_host;
      mapping->forward_port = forward_port;
      std::memcpy(&mapping->client_addr, addr, static_cast<std::size_t>(addr_len));
      mapping->client_addr_len = addr_len;
      mapping->last_active_ms = now_ms();
      listener->udp_forwards[peer_key] = mapping;
      struct sockaddr_in a4;
      struct sockaddr_in6 a6;
      if (uv_ip4_addr(forward_host.c_str(), forward_port, &a4) == 0) {
        std::memcpy(&mapping->upstream_addr, &a4, sizeof(a4));
        mapping->upstream_addr_len = static_cast<int>(sizeof(a4));
        mapping->resolved = true;
      } else if (uv_ip6_addr(forward_host.c_str(), forward_port, &a6) == 0) {
        std::memcpy(&mapping->upstream_addr, &a6, sizeof(a6));
        mapping->upstream_addr_len = static_cast<int>(sizeof(a6));
        mapping->resolved = true;
      }
      if (mapping->resolved) {
        setup_udp_mapping_handle(listener, mapping);
      } else {
        auto* ctx = new UdpResolveCtx();
        ctx->impl = this;
        ctx->mapping = mapping;
        ctx->req.data = ctx;
        mapping->resolve_ctx = ctx;
        mapping->resolve_req = &ctx->req;
        struct addrinfo hints;
        std::memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_DGRAM;
        hints.ai_protocol = IPPROTO_UDP;
        const std::string port_text = std::to_string(forward_port);
        const int rc = uv_getaddrinfo(loop_uv(), &ctx->req,
                                      &Impl::udp_forward_resolve_cb,
                                      forward_host.c_str(), port_text.c_str(), &hints);
        if (rc != 0) {
          mapping->resolve_req = nullptr;
          mapping->resolve_ctx = nullptr;
          delete ctx;
          {
            std::lock_guard<std::mutex> lock(state_mutex);
            auto current = listener_locked(listener_id);
            if (current) {
              listener_event_locked(
                  *current,
                  {{"type", "error"},
                   {"error", "UDP forward resolve failed: " + uv_error_string(rc)}});
            }
          }
          close_udp_mapping(*listener, peer_key);
          return;
        }
      }
      it = listener->udp_forwards.find(peer_key);
      if (it == listener->udp_forwards.end()) return;
    }
    auto mapping = it->second;
    if (!mapping || mapping->closed) return;
    mapping->last_active_ms = now_ms();
    if (mapping->resolved) {
      if (mapping->handle == nullptr) setup_udp_mapping_handle(listener, mapping);
      if (!mapping->closed && mapping->handle != nullptr) {
        send_udp_forward(mapping, payload, false);
      }
    } else if (mapping->pending_bytes + payload.size() <= kUdpForwardMaxPending) {
      mapping->pending.push_back(payload);
      mapping->pending_bytes += payload.size();
    }
  }

  void sweep() {
    for (SSL* ssl : retired_ssl) {
      if (ssl != nullptr) SSL_free(ssl);
    }
    retired_ssl.clear();

    for (uvcpp::uvcpp_tcp_client* client : retired) {
      if (client != nullptr) delete client;
    }
    retired.clear();

    for (uvcpp::uvcpp_tcp_server* server : retired_servers) {
      if (server != nullptr) delete server;
    }
    retired_servers.clear();

    const std::int64_t now = now_ms();
    std::vector<std::shared_ptr<Listener>> listener_copies;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      for (const auto& item : listeners) listener_copies.push_back(item.second);
    }
    for (const auto& listener : listener_copies) {
      if (!listener) continue;
      std::vector<std::string> stale;
      for (const auto& item : listener->udp_forwards) {
        if (item.second && !item.second->closed &&
            now - item.second->last_active_ms > kUdpForwardIdleMs) {
          stale.push_back(item.first);
        }
      }
      for (const auto& key : stale) close_udp_mapping(*listener, key);
    }
    std::vector<std::pair<std::string, std::string>> expired;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      for (const auto& item : sessions) {
        const auto& session = *item.second;
        if (session.state != "connecting") continue;
        if (now - session.created_ms > session.connect_timeout_ms) {
          expired.emplace_back(session.id, "connect timed out");
        }
      }
    }
    for (const auto& item : expired) {
      mark_error(item.first, item.second);
      close_active(item.first, item.second);
    }
  }

  void shutdown_loop() {
    std::vector<std::string> listener_ids;
    {
      std::lock_guard<std::mutex> lock(state_mutex);
      for (const auto& item : listeners) {
        if (item.second->state == "listening" || item.second->state == "starting") {
          listener_ids.push_back(item.first);
        }
      }
    }
    for (const auto& id : listener_ids) stop_listener_loop(id);

    std::vector<std::string> ids;
    for (const auto& item : active) ids.push_back(item.first);
    for (const auto& id : ids) close_active(id, "shutdown");

    std::vector<std::shared_ptr<ForwardSession>> forwards;
    for (const auto& item : forward_sessions) {
      if (item.second) forwards.push_back(item.second);
    }
    for (const auto& forward : forwards) {
      finish_forward_session(forward, "", "shutdown");
    }

    if (sweep_timer != nullptr) {

      uv_timer_stop(sweep_timer);
      uv_close(reinterpret_cast<uv_handle_t*>(sweep_timer),
               [](uv_handle_t* handle) {

                 delete reinterpret_cast<uv_timer_t*>(handle);
               });
      sweep_timer = nullptr;
    }
    if (wake != nullptr) {

      wake->close();
    }

  }

  void run_loop() {
    auto fail = [this](const std::string& message) {
      {
        std::lock_guard<std::mutex> lock(ready_mutex);
        start_error = message;
        ready = true;
      }
      ready_cv.notify_all();
    };

    // uvcpp_loop's constructor already initializes the loop; calling init()
    // again would run uv_loop_init on live memory.
    auto* created_loop = new uvcpp::uvcpp_loop();
    loop = created_loop;

    // The default constructor only resets the wrapper; the overload below
    // performs the single uv_async_init with our callback.
    auto* created_wake = new uvcpp::uvcpp_async();
    if (created_wake->init([this](uvcpp::uvcpp_async*) { drain(); }, loop) != 0) {
      delete created_wake;
      loop->loop_close();
      delete loop;
      loop = nullptr;
      fail("cannot initialize the transport wake handle");
      return;
    }
    wake = created_wake;

    auto* timer = new uv_timer_t();
    timer->data = this;
    if (uv_timer_init(reinterpret_cast<uv_loop_t*>(loop->get_handle()), timer) != 0) {
      delete timer;
      delete wake;
      wake = nullptr;
      loop->loop_close();
      delete loop;
      loop = nullptr;
      fail("cannot initialize the transport timer");
      return;
    }
    sweep_timer = timer;
    uv_timer_start(timer,
                   [](uv_timer_t* handle) {
                     static_cast<Impl*>(handle->data)->sweep();
                   },
                   500, 500);

    {
      std::lock_guard<std::mutex> lock(ready_mutex);
      ready = true;
    }
    ready_cv.notify_all();

    loop->run(UV_RUN_DEFAULT);


    for (auto& item : active) {
      delete item.second->client;
    }
    active.clear();
    for (auto* client : retired) delete client;
    retired.clear();
    for (SSL* ssl : retired_ssl) {
      if (ssl != nullptr) SSL_free(ssl);
    }
    retired_ssl.clear();
    forward_sessions.clear();
    for (auto* server : retired_servers) delete server;
    retired_servers.clear();
    for (auto& item : listeners) {
      if (item.second->tls_server_ctx != nullptr) {
        SSL_CTX_free(item.second->tls_server_ctx);
        item.second->tls_server_ctx = nullptr;
      }
      if (item.second->tls_client_ctx != nullptr) {
        SSL_CTX_free(item.second->tls_client_ctx);
        item.second->tls_client_ctx = nullptr;
      }
      close_listener_udp_forwards(*item.second);
      if (item.second->tcp != nullptr) {
        delete item.second->tcp;
        item.second->tcp = nullptr;
      }
      if (item.second->udp != nullptr) {
        uv_udp_recv_stop(item.second->udp);
        uv_close(reinterpret_cast<uv_handle_t*>(item.second->udp),
                 [](uv_handle_t* handle) {
                   delete static_cast<UdpContext*>(handle->data);
                   delete reinterpret_cast<uv_udp_t*>(handle);
                 });
        item.second->udp = nullptr;
      }
    }

    if (sweep_timer != nullptr) {
      uv_close(reinterpret_cast<uv_handle_t*>(sweep_timer),
               [](uv_handle_t* handle) {
                 delete reinterpret_cast<uv_timer_t*>(handle);
               });
      sweep_timer = nullptr;
    }
    if (wake != nullptr) {
      delete wake;
      wake = nullptr;
    }
    loop->loop_close();
    delete loop;
    loop = nullptr;
  }
};

TransportManager::TransportManager(std::string executable_path,
                                   std::filesystem::path certs_dir)
    : impl_(new Impl()) {
  impl_->executable_path = std::move(executable_path);
  impl_->certs_dir = std::move(certs_dir);
  impl_->thread = std::thread([this] { impl_->run_loop(); });
  std::unique_lock<std::mutex> lock(impl_->ready_mutex);
  impl_->ready_cv.wait(lock, [this] { return impl_->ready; });
}

TransportManager::~TransportManager() {

  if (!impl_->thread.joinable()) return;
  {
    std::lock_guard<std::mutex> lock(impl_->command_mutex);
    impl_->accepting = false;
    impl_->commands.push_back([this] { impl_->shutdown_loop(); });
  }
  if (impl_->wake != nullptr) impl_->wake->send();

  impl_->thread.join();

}

bool TransportManager::available() const {
  return impl_ != nullptr && impl_->start_error.empty();
}

const std::string& TransportManager::start_error() const {
  return impl_->start_error;
}

nlohmann::json TransportManager::create_tcp_session(const std::string& host,
                                                    int port,
                                                    int connect_timeout_ms,
                                                    const Socks5Proxy& proxy,
                                                    std::string* error) {
  if (!available()) {
    if (error) *error = start_error().empty() ? "transport manager is not running" : start_error();
    return {{"ok", false}, {"error", error ? *error : "transport manager is not running"}};
  }
  if (host.empty() || port <= 0 || port > 65535) {
    if (error) *error = "host and port are required";
    return {{"ok", false}, {"error", "host and port are required"}};
  }
  std::string proxy_error;
  if (!proxy.valid(&proxy_error)) {
    if (error) *error = proxy_error;
    return {{"ok", false}, {"error", proxy_error}, {"code", "invalid_proxy"}};
  }
  const int timeout = std::max(500, std::min(connect_timeout_ms, 120000));

  auto session = std::make_shared<Impl::Session>();
  session->id = make_id();
  session->host = host;
  session->port = port;
  session->connect_timeout_ms = timeout;
  session->proxy = proxy;
  session->created_ms = now_ms();
  session->created_at = now_iso8601();

  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    std::size_t live = 0;
    for (const auto& item : impl_->sessions) {
      if (item.second->state != "closed" && item.second->state != "error") ++live;
    }
    if (live >= kMaxSessions) {
      if (error) *error = "too many live TCP sessions";
      return {{"ok", false}, {"error", "too many live TCP sessions"}};
    }
    impl_->add_event_locked(*session, {{"type", "created"}});
    impl_->sessions[session->id] = session;
    while (impl_->sessions.size() > kMaxRetainedSessions) {
      auto oldest = impl_->sessions.end();
      for (auto it = impl_->sessions.begin(); it != impl_->sessions.end(); ++it) {
        if (it->second->state != "closed" && it->second->state != "error") continue;
        if (oldest == impl_->sessions.end() ||
            it->second->created_ms < oldest->second->created_ms) {
          oldest = it;
        }
      }
      if (oldest == impl_->sessions.end()) break;
      impl_->sessions.erase(oldest);
    }
  }

  const std::string id = session->id;
  if (!impl_->post([this, id, host, port, timeout, proxy] {
        impl_->start_connect(id, host, port, timeout, proxy);
      })) {
    {
      std::lock_guard<std::mutex> lock(impl_->state_mutex);
      impl_->sessions.erase(id);
    }
    if (error) *error = "transport manager is stopping";
    return {{"ok", false}, {"error", "transport manager is stopping"}};
  }

  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  auto stored = impl_->session_locked(id);
  return {{"ok", true}, {"session", impl_->snapshot_locked(*stored)}};
}

nlohmann::json TransportManager::tcp_sessions() const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  nlohmann::json out = nlohmann::json::array();
  for (const auto& item : impl_->sessions) {
    out.push_back(impl_->snapshot_locked(*item.second));
  }
  std::sort(out.begin(), out.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
    return a.value("createdAt", std::string()) > b.value("createdAt", std::string());
  });
  return {{"ok", true}, {"sessions", out}};
}

nlohmann::json TransportManager::tcp_session(const std::string& id) const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  auto session = impl_->session_locked(id);
  if (!session) return {{"ok", false}, {"error", "session not found"}};
  return {{"ok", true}, {"session", impl_->snapshot_locked(*session)}};
}

nlohmann::json TransportManager::tcp_session_events(const std::string& id,
                                                    std::uint64_t after,
                                                    int limit) const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  auto session = impl_->session_locked(id);
  if (!session) return {{"ok", false}, {"error", "session not found"}};

  const int safe_limit = std::max(1, std::min(limit, 500));
  nlohmann::json events = nlohmann::json::array();
  for (const auto& event : session->events) {
    if (event.json.value("seq", std::uint64_t{0}) <= after) continue;
    events.push_back(event.json);
    if (events.size() >= static_cast<std::size_t>(safe_limit)) break;
  }
  return {{"ok", true},
          {"session", impl_->snapshot_locked(*session)},
          {"events", events},
          {"nextSeq", session->next_seq - 1}};
}

bool TransportManager::tcp_send(const std::string& id, const std::string& payload,
                                const std::string& encoding, std::string* error) {
  std::string bytes;
  if (!decode_payload(payload, encoding, &bytes, error)) return false;
  if (bytes.empty()) {
    if (error) *error = "payload is empty";
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    auto session = impl_->session_locked(id);
    if (!session) {
      if (error) *error = "session not found";
      return false;
    }
    if (session->state != "connected") {
      if (error) *error = "session is not connected";
      return false;
    }
  }

  if (!impl_->post([this, id, bytes] { impl_->enqueue_write(id, bytes); })) {
    if (error) *error = "transport manager is stopping";
    return false;
  }
  return true;
}

bool TransportManager::tcp_close(const std::string& id, std::string* error) {
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    auto session = impl_->session_locked(id);
    if (!session) {
      if (error) *error = "session not found";
      return false;
    }
    if (session->state == "closed") return true;
  }
  if (!impl_->post([this, id] { impl_->close_active(id, "closed by user"); })) {
    if (error) *error = "transport manager is stopping";
    return false;
  }
  return true;
}

bool TransportManager::add_listener(const ListenerConfig& config,
                                    std::string* error) {
  if (!available()) {
    if (error) *error = start_error().empty() ? "transport manager is not running" : start_error();
    return false;
  }
  ListenerConfig normalized = config;
  normalize_listener_config(&normalized);
  if (!validate_listener_config(normalized, error)) return false;
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  auto existing = impl_->listener_locked(normalized.id);
  if (existing) {
    if ((existing->state == "listening" || existing->state == "starting") &&
        (existing->config.transport != normalized.transport ||
         existing->config.host != normalized.host || existing->config.port != normalized.port)) {
      if (error) *error = "stop the listener before changing transport, host or port";
      return false;
    }
    existing->config = normalized;
    existing->captures.set_limit(normalized.cache_limit_bytes);
    return true;
  }
  if (impl_->listeners.size() >= 32) {
    if (error) *error = "too many listeners";
    return false;
  }
  auto listener = std::make_shared<Impl::Listener>();
  listener->config = normalized;
  listener->captures.set_limit(normalized.cache_limit_bytes);
  impl_->listeners[normalized.id] = listener;
  return true;
}

bool TransportManager::listener_running(const std::string& id) const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  const auto listener = impl_->listener_locked(id);
  if (!listener) return false;
  if (listener->config.isolated) {
    return listener->child && listener->child->running();
  }
  // "starting" counts as alive so the supervisor does not enqueue a second
  // start while the transport loop is still binding.
  return listener->state == "listening" || listener->state == "starting";
}

bool TransportManager::start_listener(const std::string& id, std::string* error) {
  std::shared_ptr<Impl::Listener> listener;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener = impl_->listener_locked(id);
  }
  if (!listener) {
    if (error) *error = "listener not found";
    return false;
  }
  const auto fail_start = [&](const std::string& message) {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener->state = "error";
    listener->error = message;
    listener->stopped_at = now_iso8601();
    listener->runtime_cert_pem.clear();
    listener->runtime_key_pem.clear();
    listener->runtime_ephemeral = false;
    impl_->listener_event_locked(*listener, {{"type", "error"}, {"error", message}});
    if (error) *error = message;
    return false;
  };

  ListenerConfig config;
  std::string immediate_error;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    config = listener->config;
    if (!config.intercept.empty() && config.intercept != "https" &&
        config.intercept != "mysql-tls") {
      immediate_error = "intercept mode not implemented yet";
    } else {
      std::string validation_error;
      if (!validate_listener_config(config, &validation_error)) {
        immediate_error = validation_error;
      } else if (config.isolated) {
        if (listener->child && listener->child->running()) return true;
      } else if (listener->state == "listening") {
        return true;
      }
    }
  }
  if (!immediate_error.empty()) return fail_start(immediate_error);

  ListenerConfig launch_config = config;
  if (config.intercept == "https" || config.intercept == "mysql-tls") {
    ResolvedCertificate resolved;
    std::string cert_error;
    if (!resolve_certificate(config.cert_id, config.cert_pem, config.key_pem,
                             impl_->certs_dir, &resolved, &cert_error)) {
      return fail_start(cert_error.empty() ? "certificate could not be resolved"
                                           : cert_error);
    }
    if (!config.isolated) {
      std::lock_guard<std::mutex> lock(impl_->state_mutex);
      listener->runtime_cert_pem = resolved.cert_pem;
      listener->runtime_key_pem = resolved.key_pem;
      listener->runtime_ephemeral = resolved.ephemeral;
    }
    // The isolated child receives the resolved PEM pair over the private IPC
    // channel; certId is a parent-side reference and is cleared there.
    launch_config.cert_id.clear();
    launch_config.cert_pem = resolved.cert_pem;
    launch_config.key_pem = resolved.key_pem;
    launch_config.has_custom_cert = true;
  }

  if (config.isolated) {
    listener->child.reset(
        new ListenerChildService(impl_->executable_path, launch_config));
    const std::string child_id = id;
    listener->child->set_traffic_sink(
        [this, child_id](const nlohmann::json& message) {
          impl_->emit_traffic(child_id, message);
        });
    std::string child_error;
    if (!listener->child->start(&child_error)) {
      std::lock_guard<std::mutex> lock(impl_->state_mutex);
      listener->state = "error";
      listener->error = child_error.empty() ? "listener child failed to start"
                                            : child_error;
      listener->stopped_at = now_iso8601();
      listener->runtime_cert_pem.clear();
      listener->runtime_key_pem.clear();
      listener->runtime_ephemeral = false;
      impl_->listener_event_locked(*listener,
                                   {{"type", "error"}, {"error", listener->error}});
      listener->child.reset();
      if (error) *error = listener->error;
      return false;
    }
    const auto snapshot = listener->child->snapshot();
    {
      std::lock_guard<std::mutex> lock(impl_->state_mutex);
      listener->state = snapshot.value("state", std::string("listening"));
      listener->error.clear();
      listener->started_at = now_iso8601();
    }
    // A fresh child starts with an empty traffic ring and seq reset to 1.
    // Notify live subscribers so they drop stale local entries/cursors.
    impl_->emit_traffic(id, {{"type", "cleared"}});
    return true;
  }
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener->state = "starting";
  }
  if (!impl_->post([this, id] { impl_->start_listener_loop(id); })) {
    if (error) *error = "transport manager is stopping";
    return false;
  }
  return true;
}

bool TransportManager::stop_listener(const std::string& id, std::string* error) {
  std::shared_ptr<Impl::Listener> listener;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener = impl_->listener_locked(id);
    if (!listener) {
      if (error) *error = "listener not found";
      return false;
    }
    if (!listener->config.isolated && listener->state == "stopped") return true;
  }
  if (listener->config.isolated) {
    if (listener->child) {
      listener->child->stop();
      listener->child.reset();
    }
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener->state = "stopped";
    listener->stopped_at = now_iso8601();
    listener->runtime_cert_pem.clear();
    listener->runtime_key_pem.clear();
    listener->runtime_ephemeral = false;
    return true;
  }
  if (!impl_->post_wait([this, id] { impl_->stop_listener_loop(id); })) {
    if (error) *error = "transport manager is stopping";
    return false;
  }
  return true;
}

bool TransportManager::remove_listener(const std::string& id, std::string* error) {
  std::shared_ptr<Impl::Listener> listener;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener = impl_->listener_locked(id);
    if (!listener) {
      if (error) *error = "listener not found";
      return false;
    }
  }
  if (listener->config.isolated) {
    if (listener->child) {
      listener->child->stop();
      listener->child.reset();
    }
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    impl_->listeners.erase(id);
    return true;
  }
  if (!impl_->post_wait([this, id] {
        impl_->stop_listener_loop(id);
        std::lock_guard<std::mutex> lock(impl_->state_mutex);
        impl_->listeners.erase(id);
      })) {
    if (error) *error = "transport manager is stopping";
    return false;
  }
  return true;
}

nlohmann::json TransportManager::listeners() const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  nlohmann::json out = nlohmann::json::array();
  for (const auto& item : impl_->listeners) {
    if (item.second->child) {
      out.push_back(item.second->child->snapshot());
    } else {
      out.push_back(impl_->listener_snapshot_locked(*item.second));
    }
  }
  std::sort(out.begin(), out.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
    return a.value("id", std::string()) < b.value("id", std::string());
  });
  return {{"ok", true}, {"listeners", out}};
}

nlohmann::json TransportManager::listener(const std::string& id) const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  auto listener = impl_->listener_locked(id);
  if (!listener) return {{"ok", false}, {"error", "listener not found"}};
  if (listener->child) {
    return {{"ok", true}, {"listener", listener->child->snapshot()}};
  }
  return {{"ok", true}, {"listener", impl_->listener_snapshot_locked(*listener)}};
}

nlohmann::json TransportManager::listener_events(const std::string& id,
                                                 std::uint64_t after,
                                                 int limit) const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  auto listener = impl_->listener_locked(id);
  if (!listener) return {{"ok", false}, {"error", "listener not found"}};
  const int safe_limit = std::max(1, std::min(limit, 500));
  if (listener->child) {
    const auto events = listener->child->events(after, safe_limit);
    const std::uint64_t next =
        events.is_array() && !events.empty() ? events.back().value("seq", after) : after;
    return {{"ok", true},
            {"listener", listener->child->snapshot()},
            {"events", events},
            {"nextSeq", next}};
  }
  nlohmann::json events = nlohmann::json::array();
  for (const auto& event : listener->events) {
    if (event.json.value("seq", std::uint64_t{0}) <= after) continue;
    events.push_back(event.json);
    if (events.size() >= static_cast<std::size_t>(safe_limit)) break;
  }
  return {{"ok", true},
          {"listener", impl_->listener_snapshot_locked(*listener)},
          {"events", events},
          {"nextSeq", listener->next_seq - 1}};
}

nlohmann::json TransportManager::listener_sessions(const std::string& id) const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  auto listener = impl_->listener_locked(id);
  if (!listener) return {{"ok", false}, {"error", "listener not found"}};
  if (listener->child) {
    return {{"ok", true}, {"sessions", listener->child->sessions()}};
  }
  nlohmann::json sessions = nlohmann::json::array();
  for (const auto& item : listener->sessions) {
    auto snapshot = impl_->accepted_snapshot_locked(*item.second);
    snapshot["listenerId"] = id;
    sessions.push_back(snapshot);
  }
  std::sort(sessions.begin(), sessions.end(), [](const nlohmann::json& a, const nlohmann::json& b) {
    return a.value("connectedAt", std::string()) > b.value("connectedAt", std::string());
  });
  return {{"ok", true}, {"sessions", sessions}};
}

nlohmann::json TransportManager::listener_session_events(
    const std::string& id, const std::string& session_id, std::uint64_t after,
    int limit) const {
  std::lock_guard<std::mutex> lock(impl_->state_mutex);
  auto listener = impl_->listener_locked(id);
  if (!listener) return {{"ok", false}, {"error", "listener not found"}};
  if (listener->child) {
    std::string error;
    auto result = listener->child->session_events(session_id, after, limit, &error);
    if (!result.is_object()) {
      return {{"ok", false}, {"error", error.empty() ? "session not found" : error}};
    }
    return result;
  }
  auto it = listener->sessions.find(session_id);
  if (it == listener->sessions.end()) {
    return {{"ok", false}, {"error", "session not found"}};
  }
  const int safe_limit = std::max(1, std::min(limit, 500));
  nlohmann::json events = nlohmann::json::array();
  for (const auto& event : it->second->events) {
    if (event.json.value("seq", std::uint64_t{0}) <= after) continue;
    events.push_back(event.json);
    if (events.size() >= static_cast<std::size_t>(safe_limit)) break;
  }
  return {{"ok", true},
          {"session", impl_->accepted_snapshot_locked(*it->second)},
          {"events", events},
          {"nextSeq", it->second->next_seq - 1}};
}

bool TransportManager::listener_send(const std::string& id,
                                     const std::string& session_id,
                                     const std::string& peer_host, int peer_port,
                                     const std::string& payload,
                                     const std::string& encoding,
                                     std::string* error) {
  std::shared_ptr<Impl::Listener> isolated;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    auto listener = impl_->listener_locked(id);
    if (!listener) {
      if (error) *error = "listener not found";
      return false;
    }
    if (!listener->config.forward_host.empty()) {
      if (error) *error = "listener is forwarding; direct send is disabled";
      return false;
    }
    if (listener->config.isolated) isolated = listener;
  }
  if (isolated) {
    if (!isolated->child || !isolated->child->running()) {
      if (error) *error = "listener is not running";
      return false;
    }
    return isolated->child->send(session_id, peer_host, peer_port, payload,
                                 encoding, error);
  }
  std::string bytes;
  if (!decode_payload(payload, encoding, &bytes, error)) return false;
  if (bytes.empty()) {
    if (error) *error = "payload is empty";
    return false;
  }

  bool tcp_listener = false;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    auto listener = impl_->listener_locked(id);
    if (!listener) {
      if (error) *error = "listener not found";
      return false;
    }
    if (listener->state != "listening") {
      if (error) *error = "listener is not running";
      return false;
    }
    tcp_listener = listener->config.transport == "tcp";
    if (tcp_listener) {
      auto it = listener->sessions.find(session_id);
      if (it == listener->sessions.end() || it->second->client == nullptr ||
          it->second->state != "connected") {
        if (error) *error = "session is not connected";
        return false;
      }
    } else {
      if (peer_host.empty() || peer_port <= 0 || peer_port > 65535) {
        if (error) *error = "peer host and port are required";
        return false;
      }
      struct sockaddr_in addr4;
      struct sockaddr_in6 addr6;
      if (uv_ip4_addr(peer_host.c_str(), peer_port, &addr4) != 0 &&
          uv_ip6_addr(peer_host.c_str(), peer_port, &addr6) != 0) {
        if (error) *error = "peer address must be a numeric IP";
        return false;
      }
    }
  }

  if (!impl_->post([this, id, session_id, peer_host, peer_port, bytes, tcp_listener] {
        if (tcp_listener) {
          impl_->enqueue_accepted_write(id, session_id, bytes);
        } else {
          std::string ignored;
          impl_->send_udp(id, peer_host, peer_port, bytes, &ignored);
        }
      })) {
    if (error) *error = "transport manager is stopping";
    return false;
  }
  return true;
}

bool TransportManager::listener_close_session(const std::string& id,
                                              const std::string& session_id,
                                              std::string* error) {
  std::shared_ptr<Impl::Listener> isolated;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    auto listener = impl_->listener_locked(id);
    if (!listener) {
      if (error) *error = "listener not found";
      return false;
    }
    if (listener->config.isolated) isolated = listener;
  }
  if (isolated) {
    if (!isolated->child || !isolated->child->running()) {
      if (error) *error = "listener is not running";
      return false;
    }
    return isolated->child->close_session(session_id, error);
  }
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    auto listener = impl_->listener_locked(id);
    if (!listener) {
      if (error) *error = "listener not found";
      return false;
    }
    if (listener->config.transport != "tcp") {
      if (error) *error = "UDP listeners do not have sessions";
      return false;
    }
    auto it = listener->sessions.find(session_id);
    if (it == listener->sessions.end()) {
      if (error) *error = "session not found";
      return false;
    }
  }
  if (!impl_->post([this, id, session_id] {
        impl_->close_accepted(id, session_id);
      })) {
    if (error) *error = "transport manager is stopping";
    return false;
  }
  return true;
}

namespace {

nlohmann::json empty_capture_categories() {
  return {{"https", 0}, {"mysql-tls", 0}, {"plain-http", 0}, {"plain-mysql", 0}};
}

nlohmann::json capture_list_response(const nlohmann::json& source,
                                     std::size_t fallback_limit_bytes) {
  return {{"ok", true},
          {"captures", source.value("captures", nlohmann::json::array())},
          {"total", source.value("total", 0)},
          {"totalBytes", source.value("totalBytes", std::uint64_t{0})},
          {"limitBytes", source.value("limitBytes",
                                      std::uint64_t{fallback_limit_bytes})},
          {"categories", source.value("categories", empty_capture_categories())},
          {"firstSeq", source.value("firstSeq", std::uint64_t{0})},
          {"nextSeq", source.value("nextSeq", std::uint64_t{0})}};
}

}  // namespace

void TransportManager::set_traffic_sink(
    std::function<void(const std::string&, const nlohmann::json&)> sink) {
  impl_->set_traffic_sink(std::move(sink));
}

nlohmann::json TransportManager::listener_traffic(const std::string& id,
                                                  std::uint64_t after,
                                                  int limit) const {
  std::shared_ptr<Impl::Listener> listener;
  std::shared_ptr<ListenerChildService> child;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener = impl_->listener_locked(id);
    if (!listener) return {{"ok", false}, {"error", "listener not found"}};
    if (listener->config.isolated) child = listener->child;
  }
  if (listener->config.isolated) {
    if (!child || !child->running()) {
      return {{"ok", true},
              {"events", nlohmann::json::array()},
              {"firstSeq", std::uint64_t{0}},
              {"nextSeq", std::uint64_t{0}}};
    }
    std::string error;
    const auto result = child->traffic(after, limit, &error);
    if (!result.is_object()) {
      return {{"ok", false},
              {"error", error.empty() ? "listener child request failed" : error}};
    }
    return {{"ok", true},
            {"events", result.value("events", nlohmann::json::array())},
            {"firstSeq", result.value("firstSeq", std::uint64_t{0})},
            {"nextSeq", result.value("nextSeq", std::uint64_t{0})}};
  }
  auto result = listener->traffic.query(after, limit);
  result["ok"] = true;
  return result;
}

bool TransportManager::listener_clear_traffic(const std::string& id,
                                              std::string* error) {
  std::shared_ptr<Impl::Listener> listener;
  std::shared_ptr<ListenerChildService> child;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener = impl_->listener_locked(id);
    if (!listener) {
      if (error) *error = "listener not found";
      return false;
    }
    if (listener->config.isolated) child = listener->child;
  }
  if (listener->config.isolated) {
    if (!child || !child->running()) {
      impl_->emit_traffic(id, {{"type", "cleared"}});
      return true;
    }
    // The child clears its own ring and pushes traffic-cleared back through
    // its traffic sink, so the parent must not emit a duplicate.
    return child->clear_traffic(error);
  }
  listener->traffic.clear();
  impl_->emit_traffic(id, {{"type", "cleared"}});
  return true;
}

nlohmann::json TransportManager::listener_captures(const std::string& id,
                                                   const std::string& category,
                                                   const std::string& q,
                                                   int limit, int offset) const {
  std::shared_ptr<Impl::Listener> listener;
  std::shared_ptr<ListenerChildService> child;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener = impl_->listener_locked(id);
    if (!listener) return {{"ok", false}, {"error", "listener not found"}};
    if (listener->config.isolated) child = listener->child;
  }
  if (listener->config.isolated) {
    if (!child || !child->running()) {
      return capture_list_response(nlohmann::json::object(),
                                   listener->config.cache_limit_bytes);
    }
    std::string error;
    const auto result = child->captures(category, q, limit, offset, &error);
    if (!result.is_object()) {
      return {{"ok", false},
              {"error", error.empty() ? "listener child request failed" : error}};
    }
    return capture_list_response(result, listener->config.cache_limit_bytes);
  }
  return capture_list_response(listener->captures.list(category, q, limit, offset),
                               listener->config.cache_limit_bytes);
}

nlohmann::json TransportManager::listener_capture(const std::string& id,
                                                  const std::string& cid) const {
  std::shared_ptr<Impl::Listener> listener;
  std::shared_ptr<ListenerChildService> child;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener = impl_->listener_locked(id);
    if (!listener) return {{"ok", false}, {"error", "listener not found"}};
    if (listener->config.isolated) child = listener->child;
  }
  if (listener->config.isolated) {
    if (!child || !child->running()) {
      return {{"ok", false}, {"error", "capture not found"}, {"code", "not_found"}};
    }
    std::string error;
    const auto result = child->capture(cid, &error);
    if (!result.is_object()) {
      if (error == "capture not found") {
        return {{"ok", false}, {"error", error}, {"code", "not_found"}};
      }
      return {{"ok", false},
              {"error", error.empty() ? "listener child request failed" : error}};
    }
    return {{"ok", true}, {"capture", result.value("capture", nlohmann::json::object())}};
  }
  nlohmann::json detail;
  if (!listener->captures.get(cid, &detail)) {
    return {{"ok", false}, {"error", "capture not found"}, {"code", "not_found"}};
  }
  return {{"ok", true}, {"capture", detail}};
}

nlohmann::json TransportManager::listener_capture_export(
    const std::string& id, const std::string& cid, const std::string& format) const {
  std::shared_ptr<Impl::Listener> listener;
  std::shared_ptr<ListenerChildService> child;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener = impl_->listener_locked(id);
    if (!listener) return {{"ok", false}, {"error", "listener not found"}};
    if (listener->config.isolated) child = listener->child;
  }
  if (listener->config.isolated) {
    if (!child || !child->running()) {
      return {{"ok", false}, {"error", "capture not found"}, {"code", "not_found"}};
    }
    std::string error;
    const auto result = child->capture_export(cid, format, &error);
    if (!result.is_object()) {
      if (error == "capture not found") {
        return {{"ok", false}, {"error", error}, {"code", "not_found"}};
      }
      return {{"ok", false},
              {"error", error.empty() ? "listener child request failed" : error}};
    }
    return {{"ok", true},
            {"body", result.value("body", std::string())},
            {"contentType", result.value("contentType", std::string())},
            {"filename", result.value("filename", std::string())}};
  }
  nlohmann::json detail;
  if (!listener->captures.get(cid, &detail)) {
    return {{"ok", false}, {"error", "capture not found"}, {"code", "not_found"}};
  }
  CaptureExport exported;
  if (!capture_export_data(detail, format, &exported)) {
    return {{"ok", false},
            {"error", exported.error.empty() ? "capture export failed" : exported.error},
            {"code", "bad_request"}};
  }
  return {{"ok", true},
          {"body", exported.body},
          {"contentType", exported.content_type},
          {"filename", exported.filename}};
}

bool TransportManager::listener_clear_captures(const std::string& id,
                                               std::string* error) {
  std::shared_ptr<Impl::Listener> listener;
  std::shared_ptr<ListenerChildService> child;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mutex);
    listener = impl_->listener_locked(id);
    if (!listener) {
      if (error) *error = "listener not found";
      return false;
    }
    if (listener->config.isolated) child = listener->child;
  }
  if (listener->config.isolated) {
    if (!child || !child->running()) return true;
    return child->clear_captures(error);
  }
  listener->captures.clear();
  return true;
}

}  // namespace uvscope

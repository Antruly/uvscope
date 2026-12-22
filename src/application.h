#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>
#include <webapp/uvcpp_web_app.h>

#include "auth.h"
#include "certificate_manager.h"
#include "download_manager.h"
#include "files_manager.h"
#include "preview_store.h"
#include "process_manager.h"
#include "proxy_manager.h"
#include "quic_manager.h"
#include "secret_store.h"
#include "socks5_manager.h"
#include "store.h"
#include "supervisor.h"
#include "terminal_manager.h"
#include "traffic_hub.h"
#include "transport_manager.h"
#include "ws_manager.h"

namespace uvscope {

struct HttpProbeCancellation;

struct AppOptions {
  std::string host = "127.0.0.1";
  int port = 8787;
  std::filesystem::path data_dir;
  std::filesystem::path web_root;
  std::string tls_cert;
  std::string tls_key;
  // Absolute path of the running executable, used by --self-check to spawn
  // the IPC child mode.
  std::string self_path;
  bool self_check = false;
  bool open_browser = false;
};

struct AppMetrics {
  std::atomic<std::uint64_t> http_requests{0};
  std::atomic<std::uint64_t> http_errors{0};
  std::atomic<std::uint64_t> tcp_probes{0};
  std::atomic<std::uint64_t> udp_probes{0};
  std::atomic<std::uint64_t> tls_inspections{0};
  std::atomic<std::uint64_t> proxy_requests{0};
  std::atomic<std::uint64_t> proxied_bytes{0};
};

struct JobResult {
  int status = 200;
  nlohmann::json body = nlohmann::json::object();
};

class Application {
 public:
  explicit Application(AppOptions options);
  ~Application();

  int run();
  int self_check();

 private:
  void register_middleware();
  void register_public_routes();
  void register_auth_routes();
  void register_dashboard_routes();
  void register_debug_routes();
  void register_socks5_routes();
  void register_routing_routes();
  void register_terminal_routes();
  void register_file_routes();
  void register_process_routes();
  void register_browser_routes();
  void register_vscode_routes();
  void register_ws_routes();
  void register_quic_routes();
  void register_certificate_routes();
  void register_proxy_routes();
  void register_admin_routes();
  void register_update_routes();
  void install_static();

  bool post_job(std::function<JobResult()> work, uvcpp::uvcpp_web_response* resp,
                uvcpp::uvcpp_web_next next, std::function<void(JobResult&)> after = {});
  void add_history(const Principal& principal, const std::string& kind,
                   const std::string& summary, const nlohmann::json& result);
  nlohmann::json user_json(const User& user) const;
  nlohmann::json github_get(const std::string& api_path, int* error_code,
                            std::string* error) const;
  nlohmann::json update_payload();
  nlohmann::json proxy_view() const;
  bool initialize();
  void supervise_proxy(const ProxyConfig& config, bool desired);
  void supervise_listener(const ListenerConfig& config, bool desired);
  void supervise_socks5(const Socks5ServerConfig& config, bool desired);
  void supervise_terminal(const std::string& id, const std::string& name);
  void unsupervise_terminals();
  // Address groups and rules are snapshotted so a CONNECT never touches
  // SQLite; the snapshot is rebuilt whenever the API changes them.
  struct RoutingSnapshot {
    std::vector<AddressGroup> groups;
    RoutingConfig config;
  };
  void reload_routing();
  Socks5RoutePlan route_plan_for(const std::string& host, int port);

  AppOptions options_;
  Store store_;
  Auth auth_;
  std::unique_ptr<ProxyManager> proxies_;
  std::unique_ptr<TransportManager> transport_;
  std::unique_ptr<Socks5Manager> socks5_;
  std::unique_ptr<SecretStore> secrets_;
  mutable std::mutex routing_mutex_;
  std::shared_ptr<const RoutingSnapshot> routing_snapshot_;
  std::unique_ptr<TerminalManager> terminal_;
  std::unique_ptr<FilesManager> files_;
  std::unique_ptr<ProcessManager> process_manager_;
  std::unique_ptr<DownloadManager> downloads_;
  std::unique_ptr<WsManager> ws_;
  std::unique_ptr<QuicManager> quic_;
  std::unique_ptr<Supervisor> supervisor_;
  std::unique_ptr<CertificateManager> certificates_;
  PreviewStore previews_;
  std::shared_ptr<TrafficHub> traffic_hub_;
  uvcpp::uvcpp_web_app app_;
  AppMetrics metrics_;
  std::chrono::steady_clock::time_point started_;
  std::string started_at_;
  std::string web_root_;
  std::string browser_token_;

  mutable std::mutex update_mutex_;
  nlohmann::json update_cache_ = nlohmann::json::object();
  std::int64_t update_checked_at_ = 0;
  nlohmann::json repo_cache_ = nlohmann::json::object();
  std::thread update_thread_;

  struct ActiveHttpProbe {
    std::int64_t user_id = 0;
    std::shared_ptr<HttpProbeCancellation> cancellation;
  };
  std::mutex http_probes_mutex_;
  std::map<std::string, ActiveHttpProbe> http_probes_;
};

}  // namespace uvscope

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <db/uvcpp_db.h>
#include <nlohmann/json.hpp>

#include "routing.h"

namespace uvscope {

struct User {
  std::int64_t id = 0;
  std::string username;
  std::string role = "viewer";
  bool enabled = true;
  std::string created_at;
  std::string last_login;
  // Per-user capability overrides. An absent key falls back to the role
  // default; only capability keys listed in capability_valid() are accepted.
  std::map<std::string, bool> permissions;
  // Explicit filesystem roots for the file manager. Empty for an administrator
  // means "unrestricted"; empty for any other role means "no file access".
  std::vector<std::string> file_roots;
};

struct Session {
  std::string token;
  User user;
  std::int64_t expires_at = 0;
};

struct SessionInfo {
  std::string id;  // token hash, never the token itself
  std::int64_t user_id = 0;
  std::string username;
  std::string role;
  std::string created_at;
  std::int64_t expires_at = 0;
};

struct AuditEntry {
  std::int64_t id = 0;
  std::string at;
  std::int64_t user_id = 0;
  std::string username;
  std::string action;
  std::string target;
  std::string detail;
  std::string ip;
};

struct HistoryItem {
  std::int64_t id = 0;
  std::int64_t user_id = 0;
  std::string kind;
  std::string summary;
  std::string status;
  int http_status = 0;
  std::int64_t latency_ms = 0;
  std::int64_t size_bytes = 0;
  std::string detail;
  std::string created_at;
};

struct ListenerConfig {
  std::string id;
  std::string transport = "tcp";
  std::string name;
  std::string host = "127.0.0.1";
  int port = 0;
  bool auto_start = false;
  bool isolated = false;
  std::string forward_host;
  int forward_port = 0;
  bool sniff = false;
  std::string intercept;  // "" | "https" | "mysql-tls"
  std::string cert_id;
  // Custom PEM material is accepted on create/update and stored under
  // <data>/listeners/<id>/ (0600). It is never returned by API responses.
  std::string cert_pem;
  std::string key_pem;
  bool has_custom_cert = false;
  int cache_limit_bytes = 4 * 1024 * 1024;
  std::string created_at;
  std::string updated_at;
};

void normalize_listener_config(ListenerConfig* config);
bool validate_listener_config(const ListenerConfig& config, std::string* error);

struct TerminalCommand {
  std::int64_t id = 0;
  std::string command;
  std::string name_en;
  std::string name_zh;
  std::string description_en;
  std::string description_zh;
  std::string category;
  std::string platform;  // linux | windows | both
  std::string tags;
  bool quick = false;
  bool builtin = false;
  std::int64_t owner_id = 0;
  std::string created_at;
  std::string updated_at;
};

struct Socks5ServerConfig {
  std::string id;
  std::string name;
  std::string host = "127.0.0.1";
  int port = 0;
  bool auto_start = false;
  bool auth_required = false;
  std::string username;
  // PBKDF2 hash produced by password_hash(); the plaintext password is never
  // persisted or returned by the API.
  std::string password_hash;
  bool isolated = false;
  std::string created_at;
  std::string updated_at;
};

struct ProxyRule {
  std::string id;
  std::string name;
  bool enabled = true;
  std::string match_type = "prefix";  // exact | prefix | regex
  std::string pattern;                // empty = any path (other conditions decide)
  // Optional conditions, combined with AND. Empty means "no condition".
  std::string method;       // comma-separated list, e.g. "GET,POST"
  std::string host;         // exact or *.suffix; port ignored unless present
  std::string header_name;  // header must exist when value is empty
  std::string header_value;
  std::string action = "redirect";    // redirect | rewrite
  int status = 302;
  std::string destination;
  bool preserve_query = true;
};

nlohmann::json proxy_rules_json(const std::vector<ProxyRule>& rules);
nlohmann::json terminal_command_json(const TerminalCommand& command);

struct ProxyUpstream {
  std::string url;
  int weight = 1;
};

struct ProxyConfig {
  std::string id;
  std::string name;
  std::string listen_host = "127.0.0.1";
  int listen_port = 0;
  std::string target;  // primary upstream; used when upstreams is empty
  std::vector<ProxyUpstream> upstreams;
  int retries = 0;
  // Upstream I/O tuning. Clamped when loaded from SQLite and when saved.
  int connect_timeout_ms = 15000;
  int request_timeout_ms = 30000;
  int workers = 4;
  // 0 disables the breaker. After this many consecutive failures an upstream
  // is skipped for breaker_cooldown_ms, then a half-open probe is allowed.
  int breaker_threshold = 5;
  int breaker_cooldown_ms = 30000;
  bool isolated = false;
  bool auto_start = false;
  bool tls = false;
  std::string cert_path;
  std::string key_path;
  std::vector<ProxyRule> rules;
  std::string created_at;
  std::string updated_at;
};

nlohmann::json proxy_upstreams_json(const std::vector<ProxyUpstream>& upstreams);

class Store {
 public:
  Store() = default;
  ~Store();

  bool open(const std::filesystem::path& database_path, std::string* error);
  // Consistent copy of the live database via VACUUM INTO. The caller owns the
  // resulting file.
  bool backup_database(const std::string& path, std::string* error);
  void close();
  bool is_open() const { return db_.is_open(); }
  const std::string& last_error() const { return last_error_; }
  const std::filesystem::path& database_path() const { return database_path_; }

  bool migrate(std::string* error);
  bool initialized() const;
  bool initialize_admin(const std::string& username, const std::string& password, std::string* error);
  bool reset_database(std::string* error);

  std::optional<User> verify_login(const std::string& username, const std::string& password,
                                   std::string* error);
  std::optional<User> user_by_id(std::int64_t id) const;
  std::optional<User> user_by_username(const std::string& username) const;

  std::string create_session(std::int64_t user_id);
  std::optional<Session> session_by_token(const std::string& token) const;
  void delete_session(const std::string& token);
  void delete_sessions_for_user(std::int64_t user_id);
  void cleanup_sessions();
  std::vector<SessionInfo> active_sessions() const;
  bool delete_session_by_hash(const std::string& hash);

  // Append a security/team event. `username` is recorded even when the user
  // does not exist (failed logins), so user_id may be 0.
  void audit(std::int64_t user_id, const std::string& username,
             const std::string& action, const std::string& target,
             const std::string& detail, const std::string& ip);
  std::vector<AuditEntry> audit_entries(std::int64_t after, int limit) const;

  std::vector<User> list_users() const;
  bool create_user(const std::string& username, const std::string& password,
                   const std::string& role, std::string* error);
  bool update_user(std::int64_t id, const std::optional<std::string>& role,
                   const std::optional<bool>& enabled,
                   const std::optional<std::string>& new_password, std::string* error);
  // Replace the stored capability overrides and file roots. `permissions` must
  // be an object of capability -> bool; `file_roots` must be an array of
  // absolute path strings (an empty array clears the explicit roots).
  bool set_user_access(std::int64_t id, const nlohmann::json& permissions,
                       const nlohmann::json& file_roots, std::string* error);
  bool delete_user(std::int64_t id, std::string* error);
  bool change_password(std::int64_t user_id, const std::string& new_password,
                       std::string* error);
  bool set_last_login(std::int64_t user_id);

  std::string setting(const std::string& key, const std::string& fallback = std::string()) const;
  bool set_setting(const std::string& key, const std::string& value, std::string* error);
  std::map<std::string, bool> module_states() const;
  bool module_enabled(const std::string& module) const;
  bool set_module_enabled(const std::string& module, bool enabled, std::string* error);
  bool reset_module(const std::string& module, std::string* error);

  void add_history(HistoryItem item);
  std::vector<HistoryItem> history(const std::string& kind, int limit) const;
  std::int64_t history_count(const std::string& kind, std::int64_t since) const;
  bool clear_history(const std::string& kind, std::string* error);
  bool clear_all_history(std::string* error);

  std::vector<ListenerConfig> listeners() const;
  std::optional<ListenerConfig> listener(const std::string& id) const;
  bool save_listener(const ListenerConfig& listener, std::string* error);
  bool delete_listener(const std::string& id, std::string* error);

  std::vector<TerminalCommand> terminal_commands(
      std::int64_t owner_id, const std::string& platform,
      const std::string& category, const std::string& search, bool all) const;
  std::optional<TerminalCommand> terminal_command(std::int64_t id) const;
  bool add_terminal_command(TerminalCommand& command, std::string* error);
  bool update_terminal_command(const TerminalCommand& command, std::int64_t owner_id,
                               bool admin, std::string* error);
  bool delete_terminal_command(std::int64_t id, std::int64_t owner_id, bool admin,
                               std::string* error);
  bool restore_terminal_commands(std::string* error);

  std::vector<Socks5ServerConfig> socks5_servers() const;
  std::optional<Socks5ServerConfig> socks5_server(const std::string& id) const;
  bool save_socks5_server(const Socks5ServerConfig& server, std::string* error);
  bool delete_socks5_server(const std::string& id, std::string* error);

  // Address groups and routing rules shared by the outbound proxy clients.
  // Built-in groups live in routing.cpp; only custom groups are persisted.
  std::vector<AddressGroup> address_groups() const;
  bool save_address_groups(const std::vector<AddressGroup>& groups, std::string* error);
  RoutingConfig routing_config() const;
  bool save_routing_config(const RoutingConfig& config, std::string* error);

  std::vector<ProxyConfig> proxies() const;
  std::optional<ProxyConfig> proxy(const std::string& id) const;
  bool save_proxy(const ProxyConfig& proxy, std::string* error);
  bool delete_proxy(const std::string& id, std::string* error);

  std::int64_t user_count() const;

 private:
  bool exec(const std::string& sql, std::string* error);
  bool exec(const std::string& sql, const uvcpp::uvcpp_db_params& params, std::string* error);
  std::optional<uvcpp::uvcpp_db_table> query(const std::string& sql,
                                             const uvcpp::uvcpp_db_params& params = {},
                                             std::string* error = nullptr) const;
  void set_error(const std::string& message) const;
  static User row_to_user(const uvcpp::uvcpp_db_row& row);
  static ProxyConfig row_to_proxy(const uvcpp::uvcpp_db_row& row);

  mutable uvcpp::uvcpp_db_client db_;
  mutable std::string last_error_;
  std::filesystem::path database_path_;
};

const char* role_permission_summary(const std::string& role);
bool role_valid(const std::string& role);
bool role_can(const std::string& role, const std::string& permission);

// Desktop/file capabilities that may be overridden per user.
bool capability_valid(const std::string& permission);
bool capability_default(const std::string& role, const std::string& permission);
// Effective permission: per-user override, then capability default, then the
// legacy role matrix for permissions that predate capabilities.
bool user_can(const User& user, const std::string& permission);
nlohmann::json capability_effective_json(const User& user);
std::vector<std::string> capability_keys();

}  // namespace uvscope

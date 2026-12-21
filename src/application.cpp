#include "application.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <regex>
#include <sstream>
#include <thread>
#include <type_traits>
#include <vector>

#include <uv.h>
#include <nlohmann/json.hpp>
#include <req/uvcpp_work.h>
#include <uvcpp/uvcpp_config.h>
#include <uvcpp/uvcpp_threadpool.h>
#include <uvcpp/uvcpp_version.h>
#include <ssl/uvcpp_ssl_context.h>
#include <web/uvcpp_http_client.h>
#include <web/uvcpp_http_request.h>
#include <web/uvcpp_http_response.h>
#include <web/uvcpp_ws_connection.h>
#include <webapp/uvcpp_web_static.h>

#include "capture_store.h"
#include "certificate.h"
#include "crypto.h"
#include "firewall.h"
#include "http_probe.h"
#include "ipc.h"
#include "listener_child.h"
#include "mitm_certs.h"
#include "mysql_protocol.h"
#include "net_probe.h"
#include "protocol_sniff.h"
#include "proxy_child.h"
#include "secret_store.h"
#include "tls_probe.h"
#include "util.h"
#include "version.h"

namespace uvscope {
namespace {

volatile std::sig_atomic_t g_signal_stop = 0;

extern "C" void handle_stop_signal(int) { g_signal_stop = 1;  }

void send_json(uvcpp::uvcpp_web_response& resp, int status, const nlohmann::json& body) {
  std::string text = body.dump();
  resp.status(status).set_header("cache-control", "no-store").json_str(std::move(text));
  resp.end();
}

void send_ok(uvcpp::uvcpp_web_response& resp, nlohmann::json body = nlohmann::json::object()) {
  body["ok"] = true;
  send_json(resp, 200, body);
}

void send_error(uvcpp::uvcpp_web_response& resp, int status, const std::string& error,
                const std::string& code = std::string()) {
  nlohmann::json body = {{"ok", false}, {"error", error}};
  if (!code.empty()) body["code"] = code;
  send_json(resp, status, body);
}

nlohmann::json auth_permissions(const User& user) {
  nlohmann::json permissions = capability_effective_json(user);
  permissions["admin.users"] = user_can(user, "admin.users");
  permissions["admin.settings"] = user_can(user, "admin.settings");
  permissions["admin.reset"] = user_can(user, "admin.reset");
  permissions["debug"] = user_can(user, "debug");
  return permissions;
}

std::optional<nlohmann::json> parse_json(const uvcpp::uvcpp_web_request& req,
                                         uvcpp::uvcpp_web_response& resp) {
  if (!req.is_json()) {
    send_error(resp, 415, "expected application/json", "unsupported_media_type");
    return std::nullopt;
  }
  nlohmann::json body = nlohmann::json::parse(req.body_str(), nullptr, false);
  if (body.is_discarded() || !body.is_object()) {
    send_error(resp, 400, "invalid JSON body", "bad_request");
    return std::nullopt;
  }
  return body;
}

std::string string_field(const nlohmann::json& body, const char* key,
                         const std::string& fallback = std::string()) {
  if (!body.contains(key) || !body[key].is_string()) return fallback;
  return body[key].get<std::string>();
}

int int_field(const nlohmann::json& body, const char* key, int fallback) {
  if (!body.contains(key) || !body[key].is_number_integer()) return fallback;
  return body[key].get<int>();
}

bool bool_field(const nlohmann::json& body, const char* key, bool fallback) {
  if (!body.contains(key) || !body[key].is_boolean()) return fallback;
  return body[key].get<bool>();
}

void parse_listener_fields(const nlohmann::json& body, ListenerConfig* config) {
  config->name = string_field(body, "name");
  config->host = string_field(body, "host", "127.0.0.1");
  config->port = int_field(body, "port", 0);
  config->auto_start = bool_field(body, "autoStart", false);
  config->isolated = bool_field(body, "isolated", false);
  config->forward_host = string_field(body, "forwardHost");
  config->forward_port = int_field(body, "forwardPort", 0);
  config->sniff = bool_field(body, "sniff", false);
  config->intercept = string_field(body, "intercept");
  config->cert_id = string_field(body, "certId");
  config->cert_pem = string_field(body, "certPem");
  config->key_pem = string_field(body, "keyPem");
  config->has_custom_cert = !config->cert_pem.empty() || !config->key_pem.empty();
  config->cache_limit_bytes =
      body.contains("cacheLimitBytes")
          ? int_field(body, "cacheLimitBytes", 4 * 1024 * 1024)
          : 4 * 1024 * 1024;
}

bool supervisor_desired(Supervisor* supervisor, const std::string& id, bool fallback) {
  if (supervisor == nullptr) return fallback;
  const auto snapshot = supervisor->snapshot();
  for (const auto& item : snapshot.value("services", nlohmann::json::array())) {
    if (item.value("id", std::string()) == id) return item.value("desired", fallback);
  }
  return fallback;
}

bool safe_preview_base(const std::string& value) {
  if (value.size() > 4096) return false;
  if (value.rfind("http://", 0) != 0 && value.rfind("https://", 0) != 0) return false;
  return value.find_first_of("\"'<>\r\n") == std::string::npos;
}

std::string html_attr_escape(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '"': out += "&quot;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

std::string preview_document(std::string html, const std::string& base_url) {
  if (base_url.empty()) return html;
  const std::string base = "<base href=\"" + html_attr_escape(base_url) + "\">";
  if (std::regex_search(html, std::regex("<head[^>]*>", std::regex::icase))) {
    return std::regex_replace(html, std::regex("<head[^>]*>", std::regex::icase),
                              "$&" + base, std::regex_constants::format_first_only);
  }
  if (std::regex_search(html, std::regex("<html[^>]*>", std::regex::icase))) {
    return std::regex_replace(html, std::regex("<html[^>]*>", std::regex::icase),
                              "$&<head>" + base + "</head>",
                              std::regex_constants::format_first_only);
  }
  return "<head>" + base + "</head>" + html;
}

Socks5Proxy proxy_field(const nlohmann::json& body) {
  Socks5Proxy proxy;
  if (!body.contains("proxy") || !body["proxy"].is_object()) return proxy;
  const auto& value = body["proxy"];
  proxy.host = string_field(value, "host");
  proxy.port = int_field(value, "port", 0);
  proxy.username = string_field(value, "username");
  proxy.password = string_field(value, "password");
  return proxy;
}


template <typename WsConnection>
struct TerminalWsAttachment {
  TerminalManager* manager = nullptr;
  std::string id;
  WsConnection* conn = nullptr;
  uv_timer_t* timer = nullptr;
  std::uint64_t last_seq = 0;
  bool exit_sent = false;
  bool closing = false;
};

template <typename WsConnection>
void terminal_ws_cleanup(uv_timer_t* timer) {
  auto* att = static_cast<TerminalWsAttachment<WsConnection>*>(timer->data);
  if (att == nullptr) return;
  if (att->closing) return;
  att->closing = true;
  att->conn = nullptr;
  uv_timer_stop(timer);
  uv_close(reinterpret_cast<uv_handle_t*>(timer), [](uv_handle_t* handle) {
    delete static_cast<TerminalWsAttachment<WsConnection>*>(handle->data);
  });
}

template <typename WsConnection>
void terminal_ws_tick(uv_timer_t* timer) {
  auto* att = static_cast<TerminalWsAttachment<WsConnection>*>(timer->data);
  if (att == nullptr || att->conn == nullptr || att->manager == nullptr) {
    uv_timer_stop(timer);
    return;
  }
  const auto result = att->manager->output(att->id, att->last_seq, 200);
  if (!result.value("ok", false)) {
    att->conn->close(uvcpp::ws_close_code::INTERNAL_ERROR, "terminal not found");
    return;
  }
  if (result.value("missed", false)) {
    static const std::string reset = R"({"type":"reset"})";
    att->conn->send_text(reset.data(), reset.size());
    att->last_seq = 0;
  }
  std::size_t sent_bytes = 0;
  for (const auto& chunk : result["chunks"]) {
    const auto decoded = base64_decode(chunk.value("data", std::string()));
    if (!decoded) continue;
    if (att->conn->send_binary(decoded->data(), decoded->size()) != 0) break;
    att->last_seq = chunk.value("seq", att->last_seq);
    sent_bytes += decoded->size();
    if (sent_bytes >= 128 * 1024) break;
  }
  const auto session = result["session"];
  const std::string state = session.value("state", std::string());
  const bool isolated = session.value("isolated", false);
  const std::uint64_t next_seq = result.value("nextSeq", std::uint64_t{0});
  if (att->exit_sent && state == "running") {
    // A supervised isolated child came back with a fresh shell. The output
    // poll already reset the client because its sequence numbers restarted.
    att->exit_sent = false;
    uv_timer_start(timer, terminal_ws_tick<WsConnection>, 25, 25);
  }
  if (!att->exit_sent && (state == "exited" || state == "error") &&
      att->last_seq >= next_seq) {
    nlohmann::json message = {{"type", "exit"},
                              {"state", state},
                              {"code", session.value("exitCode", -1)}};
    const std::string text = message.dump();
    att->conn->send_text(text.data(), text.size());
    att->exit_sent = true;
    if (isolated) {
      // Keep watching at a low rate so a supervisor restart can reattach.
      uv_timer_start(timer, terminal_ws_tick<WsConnection>, 500, 500);
    } else {
      uv_timer_stop(timer);
    }
  }
}


void apply_terminal_command(const nlohmann::json& body, TerminalCommand* command) {
  if (body.contains("command")) command->command = string_field(body, "command");
  const std::string generic_name = string_field(body, "name");
  if (!generic_name.empty()) {
    command->name_en = generic_name;
    command->name_zh = generic_name;
  }
  if (body.contains("nameEn")) command->name_en = string_field(body, "nameEn");
  if (body.contains("nameZh")) command->name_zh = string_field(body, "nameZh");
  const std::string generic_desc = string_field(body, "description");
  if (!generic_desc.empty()) {
    command->description_en = generic_desc;
    command->description_zh = generic_desc;
  }
  if (body.contains("descriptionEn")) {
    command->description_en = string_field(body, "descriptionEn");
  }
  if (body.contains("descriptionZh")) {
    command->description_zh = string_field(body, "descriptionZh");
  }
  if (body.contains("category")) command->category = string_field(body, "category");
  if (body.contains("platform")) command->platform = lower(string_field(body, "platform"));
  if (body.contains("tags")) command->tags = string_field(body, "tags");
  if (body.contains("quick")) command->quick = bool_field(body, "quick", false);
}

bool validate_terminal_command(const TerminalCommand& command, std::string* error) {
  if (command.command.empty() || command.command.size() > 2048) {
    if (error) *error = "command must be 1-2048 characters";
    return false;
  }
  if (command.name_en.empty() && command.name_zh.empty()) {
    if (error) *error = "name is required";
    return false;
  }
  if (command.name_en.size() > 120 || command.name_zh.size() > 120) {
    if (error) *error = "name must be at most 120 characters";
    return false;
  }
  if (command.description_en.size() > 2000 || command.description_zh.size() > 2000) {
    if (error) *error = "description must be at most 2000 characters";
    return false;
  }
  if (command.category.empty() || command.category.size() > 40) {
    if (error) *error = "category must be 1-40 characters";
    return false;
  }
  if (command.platform != "linux" && command.platform != "windows" &&
      command.platform != "both") {
    if (error) *error = "platform must be linux, windows or both";
    return false;
  }
  return true;
}

std::vector<ProxyRule> proxy_rules_field(const nlohmann::json& body, std::string* error) {
  std::vector<ProxyRule> rules;
  if (!body.contains("rules")) return rules;
  if (!body["rules"].is_array()) {
    if (error) *error = "rules must be an array";
    return {};
  }
  if (body["rules"].size() > 64) {
    if (error) *error = "at most 64 routing rules are allowed";
    return {};
  }
  std::size_t index = 0;
  for (const auto& item : body["rules"]) {
    ++index;
    const std::string label = "rule " + std::to_string(index);
    if (!item.is_object()) {
      if (error) *error = label + " must be an object";
      return {};
    }
    ProxyRule rule;
    rule.id = string_field(item, "id");
    if (rule.id.empty()) rule.id = make_id();
    rule.name = string_field(item, "name");
    rule.enabled = bool_field(item, "enabled", true);
    rule.match_type = lower(string_field(item, "matchType", "prefix"));
    rule.pattern = string_field(item, "pattern");
    rule.method = trim(string_field(item, "method"));
    for (char& c : rule.method) {
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    rule.host = lower(trim(string_field(item, "host")));
    rule.header_name = trim(string_field(item, "headerName"));
    rule.header_value = string_field(item, "headerValue");
    rule.action = lower(string_field(item, "action", "redirect"));
    rule.status = int_field(item, "status", 302);
    rule.destination = string_field(item, "destination");
    rule.preserve_query = bool_field(item, "preserveQuery", true);
    if (rule.match_type != "exact" && rule.match_type != "prefix" &&
        rule.match_type != "regex") {
      if (error) *error = label + ": matchType must be exact, prefix or regex";
      return {};
    }
    if (rule.pattern.size() > 512) {
      if (error) *error = label + ": pattern must be at most 512 characters";
      return {};
    }
    if (rule.pattern.empty() && rule.method.empty() && rule.host.empty() &&
        rule.header_name.empty()) {
      if (error) *error = label + ": needs a path pattern, method, host or header";
      return {};
    }
    if (!rule.method.empty()) {
      std::size_t start = 0;
      while (start <= rule.method.size()) {
        const std::size_t comma = rule.method.find(',', start);
        const std::string token = trim(rule.method.substr(
            start, comma == std::string::npos ? std::string::npos : comma - start));
        if (token.empty() || token.size() > 20) {
          if (error) *error = label + ": method must be a comma-separated list";
          return {};
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
      }
    }
    if (rule.host.size() > 253 ||
        rule.host.find_first_of(" \t\r\n/") != std::string::npos) {
      if (error) *error = label + ": host is not a valid host name or *.suffix";
      return {};
    }
    if (rule.header_name.size() > 128 ||
        rule.header_name.find_first_of(":\r\n") != std::string::npos) {
      if (error) *error = label + ": headerName is not a valid header";
      return {};
    }
    if (rule.header_value.size() > 2048) {
      if (error) *error = label + ": headerValue must be at most 2048 characters";
      return {};
    }
    if (rule.match_type == "regex" && !rule.pattern.empty()) {
      try {
        std::regex compiled(rule.pattern);
        (void)compiled;
      } catch (const std::regex_error& err) {
        if (error) *error = label + ": invalid regex (" + err.what() + ")";
        return {};
      }
    }
    if (rule.action != "redirect" && rule.action != "rewrite") {
      if (error) *error = label + ": action must be redirect or rewrite";
      return {};
    }
    if (rule.status != 301 && rule.status != 302 && rule.status != 303 &&
        rule.status != 307 && rule.status != 308) {
      if (error) *error = label + ": status must be 301, 302, 303, 307 or 308";
      return {};
    }
    if (rule.destination.empty() || rule.destination.size() > 2048) {
      if (error) *error = label + ": destination must be 1-2048 characters";
      return {};
    }
    if (rule.action == "rewrite" && rule.destination.front() != '/' &&
        rule.destination.front() != '$') {
      if (error) *error = label + ": rewrite destinations must start with / or a variable";
      return {};
    }
    rules.push_back(std::move(rule));
  }
  return rules;
}

std::vector<HttpHeaderInput> header_fields(const nlohmann::json& body) {
  std::vector<HttpHeaderInput> headers;
  if (!body.contains("headers") || !body["headers"].is_array()) return headers;
  for (const auto& item : body["headers"]) {
    if (!item.is_object()) continue;
    const std::string name = string_field(item, "name");
    if (name.empty()) continue;
    headers.push_back({name, string_field(item, "value")});
  }
  return headers;
}

bool decode_body(const HttpProbeInput& input, std::string* body_out,
                 std::string* error) {
  if (input.body_encoding != "base64") {
    *body_out = input.body;
    return true;
  }
  const auto decoded = base64_decode(input.body);
  if (!decoded) {
    if (error) *error = "body is not valid base64";
    return false;
  }
  *body_out = *decoded;
  return true;
}

bool validate_workspace(const nlohmann::json& workspace, std::string* error) {
  if (!workspace.is_object()) {
    if (error) *error = "workspace must be an object";
    return false;
  }
  const auto check_string = [error](const nlohmann::json& value, std::size_t limit,
                                    const char* label) {
    if (!value.is_string() || value.get<std::string>().size() > limit) {
      if (error) *error = std::string(label) + " must be a string of at most " +
                          std::to_string(limit) + " characters";
      return false;
    }
    return true;
  };
  const auto limits = [error](const nlohmann::json& value, const char* label,
                              std::size_t limit) {
    if (!value.is_array() || value.size() > limit) {
      if (error) *error = std::string(label) + " must be an array of at most " +
                          std::to_string(limit) + " items";
      return false;
    }
    return true;
  };
  if (workspace.contains("activeEnvironmentId") &&
      !check_string(workspace["activeEnvironmentId"], 128, "activeEnvironmentId")) {
    return false;
  }
  if (!limits(workspace.value("environments", nlohmann::json::array()),
              "environments", 50)) {
    return false;
  }
  for (const auto& environment : workspace.value("environments", nlohmann::json::array())) {
    if (!environment.is_object() ||
        !check_string(environment.value("id", nlohmann::json("")), 128, "environment id") ||
        !check_string(environment.value("name", nlohmann::json("")), 128, "environment name")) {
      return false;
    }
    const auto variables = environment.value("variables", nlohmann::json::array());
    if (!limits(variables, "environment variables", 200)) return false;
    for (const auto& variable : variables) {
      if (!variable.is_object() ||
          !check_string(variable.value("key", nlohmann::json("")), 128, "variable key") ||
          !check_string(variable.value("value", nlohmann::json("")), 8192, "variable value")) {
        return false;
      }
    }
  }
  const auto collections = workspace.value("collections", nlohmann::json::array());
  if (!limits(collections, "collections", 100)) return false;
  for (const auto& collection : collections) {
    if (!collection.is_object() ||
        !check_string(collection.value("id", nlohmann::json("")), 128, "collection id") ||
        !check_string(collection.value("name", nlohmann::json("")), 128, "collection name")) {
      return false;
    }
    const auto items = collection.value("items", nlohmann::json::array());
    if (!limits(items, "collection items", 500)) return false;
    for (const auto& item : items) {
      if (!item.is_object() ||
          !check_string(item.value("name", nlohmann::json("")), 128, "item name") ||
          !check_string(item.value("method", nlohmann::json("GET")), 20, "item method") ||
          !check_string(item.value("url", nlohmann::json("")), 4096, "item URL") ||
          !check_string(item.value("body", nlohmann::json("")), 262144, "item body")) {
        return false;
      }
      const auto headers = item.value("headers", nlohmann::json::array());
      if (!limits(headers, "item headers", 100)) return false;
      for (const auto& header : headers) {
        if (!header.is_object() ||
            !check_string(header.value("name", nlohmann::json("")), 128, "header name") ||
            !check_string(header.value("value", nlohmann::json("")), 8192, "header value")) {
          return false;
        }
      }
    }
  }
  if (workspace.dump().size() > 2 * 1024 * 1024) {
    if (error) *error = "workspace exceeds 2 MiB";
    return false;
  }
  return true;
}

void audit_event(Store& store, const uvcpp::uvcpp_web_request& req,
                 const User& user, const std::string& action,
                 const std::string& target, const std::string& detail) {
  store.audit(user.id, user.username, action, target, detail, req.peer_ip());
}

void audit_event(Store& store, const uvcpp::uvcpp_web_request& req,
                 const std::string& username, const std::string& action,
                 const std::string& target, const std::string& detail) {
  store.audit(0, username, action, target, detail, req.peer_ip());
}

HttpProbeInput http_input_field(const nlohmann::json& body) {
  HttpProbeInput input;
  input.url = string_field(body, "url");
  input.method = string_field(body, "method", "GET");
  input.headers = header_fields(body);
  input.body = string_field(body, "body");
  input.body_encoding = lower(string_field(body, "bodyEncoding", "text"));
  input.timeout_ms = int_field(body, "timeoutMs", 20000);
  input.protocol = string_field(body, "protocol", "auto");
  input.insecure = bool_field(body, "insecure", false);
  // `decompress` is the current name; `compression` is kept as an alias for
  // older clients. Without either field, decode by default.
  if (body.contains("decompress")) {
    input.decompress = bool_field(body, "decompress", true);
  } else if (body.contains("compression")) {
    input.decompress = bool_field(body, "compression", true);
  }
  input.proxy = proxy_field(body);
  input.max_body_bytes = 4 * 1024 * 1024;
  return input;
}

std::vector<int> version_parts(std::string text) {
  text = trim(text);
  if (!text.empty() && (text[0] == 'v' || text[0] == 'V')) text.erase(text.begin());
  std::vector<int> parts;
  std::string current;
  for (char c : text) {
    if (c >= '0' && c <= '9') {
      current.push_back(c);
    } else if (!current.empty()) {
      parts.push_back(std::atoi(current.c_str()));
      current.clear();
      if (c == '-') break;
    }
  }
  if (!current.empty()) parts.push_back(std::atoi(current.c_str()));
  while (parts.size() < 3) parts.push_back(0);
  return parts;
}

bool version_newer(const std::string& latest, const std::string& current) {
  const auto a = version_parts(latest);
  const auto b = version_parts(current);
  return a > b;
}

std::string host_for_url(const std::string& configured) {
  if (configured.empty() || configured == "0.0.0.0" || configured == "::" || configured == "[::]") {
    return "127.0.0.1";
  }
  if (configured.find(':') != std::string::npos && configured.front() != '[') {
    return "[" + configured + "]";
  }
  return configured;
}

void open_browser(const std::string& url) {
#if defined(_WIN32)
  std::string command = "start \"\" \"" + url + "\"";
#elif defined(__APPLE__)
  std::string command = "open \"" + url + "\" >/dev/null 2>&1 &";
#else
  std::string command = "xdg-open \"" + url + "\" >/dev/null 2>&1 &";
#endif
  const int ignored = std::system(command.c_str());
  (void)ignored;
}

std::string platform_name() {
#if defined(_WIN32)
  return "Windows";
#elif defined(__APPLE__)
  return "macOS";
#elif defined(__linux__)
  return "Linux";
#else
  return "Unknown";
#endif
}

bool module_id_valid(const std::string& module) {
  return module == "http" || module == "websocket" || module == "tcpudp" || module == "soap" ||
         module == "tls" || module == "proxy" || module == "terminal" || module == "all";
}

}  // namespace

Application::Application(AppOptions options)
    : options_(std::move(options)),
      store_(),
      auth_(store_),
      proxies_(nullptr),
      app_(),
      started_(std::chrono::steady_clock::now()),
      started_at_(now_iso8601()) {}

Application::~Application() {
  if (update_thread_.joinable()) update_thread_.join();
  // The watchdog reads the managers through callbacks; stop it before any of
  // them are reset.
  if (supervisor_) supervisor_->stop();

  if (transport_) transport_->set_traffic_sink(nullptr);
  terminal_.reset();
  socks5_.reset();
  transport_.reset();

  if (proxies_) proxies_->stop_all();
}

void Application::supervise_proxy(const ProxyConfig& config, bool desired) {
  if (!supervisor_) return;
  const std::string id = config.id;
  supervisor_->register_service(
      "proxy", id, config.name, desired,
      [this, id](std::string* error) { return proxies_->start(id, error); },
      [this, id](std::string* error) { return proxies_->stop(id, error); },
      [this, id] { return proxies_->is_running(id); });
}

void Application::supervise_listener(const ListenerConfig& config, bool desired) {
  if (!supervisor_ || !transport_) return;
  const std::string id = config.id;
  const std::string name = config.name.empty() ? id : config.name;
  supervisor_->register_service(
      "listener", id, name, desired,
      [this, id](std::string* error) { return transport_->start_listener(id, error); },
      [this, id](std::string* error) { return transport_->stop_listener(id, error); },
      [this, id] { return transport_->listener_running(id); });
}

void Application::supervise_socks5(const Socks5ServerConfig& config, bool desired) {
  if (!supervisor_ || !socks5_) return;
  const std::string id = config.id;
  const std::string name = config.name.empty() ? id : config.name;
  supervisor_->register_service(
      "socks5", id, name, desired,
      [this, id](std::string* error) { return socks5_->start_server(id, error); },
      [this, id](std::string* error) { return socks5_->stop_server(id, error); },
      [this, id] { return socks5_->server_running(id); });
}

void Application::supervise_terminal(const std::string& id, const std::string& name) {
  if (!supervisor_ || !terminal_) return;
  supervisor_->register_service(
      "terminal", id, name.empty() ? id : name, true,
      [this, id](std::string* error) { return terminal_->restart(id, error); },
      [this, id](std::string* error) { return terminal_->stop_runtime(id, error); },
      [this, id] { return terminal_->session_running(id); });
}

void Application::unsupervise_terminals() {
  if (supervisor_) supervisor_->unregister_kind("terminal");
}

bool Application::initialize() {
  std::string error;
  if (!ensure_directory(options_.data_dir, &error)) {
    std::fprintf(stderr, "uvscope: cannot create data directory: %s\n", error.c_str());
    return false;
  }
  {
    const auto token_path = options_.data_dir / "browser-token";
    std::ifstream input(token_path);
    std::string token;
    if (input) std::getline(input, token);
    token.erase(std::remove_if(token.begin(), token.end(),
                               [](unsigned char c) {
                                 return std::isspace(c) != 0;
                               }),
                token.end());
    if (token.empty()) {
      token = random_hex(32);
      std::ofstream output(token_path, std::ios::trunc);
      output << token << "\n";
      output.close();
      std::error_code permission_error;
      std::filesystem::permissions(
          token_path,
          std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
          std::filesystem::perm_options::replace, permission_error);
    }
    browser_token_ = token;
  }
  if (!store_.open(options_.data_dir / "uvscope.db", &error)) {
    std::fprintf(stderr, "uvscope: cannot open database: %s\n", error.c_str());
    return false;
  }
  secrets_.reset(new SecretStore(options_.data_dir / "routing.key"));
  reload_routing();
  proxies_.reset(new ProxyManager(store_, options_.self_path));
  supervisor_.reset(new Supervisor(
      [this](std::function<void()> fn) { app_.post(std::move(fn)); }));
  traffic_hub_ = std::make_shared<TrafficHub>();
  transport_.reset(new TransportManager(options_.self_path, options_.data_dir / "certs"));
  {
    auto hub = traffic_hub_;
    transport_->set_traffic_sink(
        [this, hub](const std::string& id, const nlohmann::json& message) {
          // The sink is called from the transport loop or the isolated child
          // IPC thread; hop to the app loop before touching WebSockets.
          app_.post([hub, id, message] { hub->publish(id, message); });
        });
  }
  if (!transport_->available()) {
    std::fprintf(stderr, "uvscope: transport sessions unavailable: %s\n",
                 transport_->start_error().c_str());
  } else {
    for (const auto& listener : store_.listeners()) {
      if (!transport_->add_listener(listener, nullptr)) continue;
      supervise_listener(listener, listener.auto_start);
      if (listener.auto_start) transport_->start_listener(listener.id, nullptr);
    }
  }
  for (const auto& config : store_.proxies()) {
    supervise_proxy(config, config.auto_start);
  }
  socks5_.reset(new Socks5Manager(options_.self_path));
  socks5_->set_route_decider(
      [this](const std::string& host, int port) {
        return route_plan_for(host, port);
      });
  for (const auto& server : store_.socks5_servers()) {
    if (!socks5_->add_server(server, nullptr)) continue;
    supervise_socks5(server, server.auto_start);
    if (server.auto_start) socks5_->start_server(server.id, nullptr);
  }
  certificates_.reset(new CertificateManager(options_.data_dir / "certs"));
  downloads_.reset(new DownloadManager(options_.data_dir));
  files_.reset(new FilesManager(options_.data_dir));
  process_manager_.reset(new ProcessManager());
  ws_.reset(new WsManager());
  quic_.reset(new QuicManager());
  terminal_.reset(new TerminalManager(options_.self_path));
  if (!terminal_->available()) {
    std::fprintf(stderr, "uvscope: terminal sessions unavailable: %s\n",
                 terminal_->start_error().c_str());
  }
  web_root_ = options_.web_root.string();
  if (!web_root_.empty()) {
    std::error_code ec;
    web_root_ = std::filesystem::weakly_canonical(options_.web_root, ec).string();
  }

  app_.set_host(options_.host)
      .set_port(options_.port)
      .set_max_body_size(16 * 1024 * 1024)
      .set_access_log(false)
      .set_server_header("uvscope")
      .set_compression(true)
      .set_shutdown_grace_ms(1500);
  if (!options_.tls_cert.empty() || !options_.tls_key.empty()) {
    if (options_.tls_cert.empty() || options_.tls_key.empty()) {
      std::fprintf(stderr, "uvscope: --tls-cert and --tls-key must be supplied together\n");
      return false;
    }
    app_.enable_ssl(options_.tls_cert, options_.tls_key);
    if (!app_.ssl_error().empty()) {
      std::fprintf(stderr, "uvscope: TLS setup failed: %s\n", app_.ssl_error().c_str());
      return false;
    }
  }

  register_middleware();
  register_public_routes();
  register_auth_routes();
  register_dashboard_routes();
  register_debug_routes();
  register_socks5_routes();
  register_routing_routes();
  register_terminal_routes();
  register_file_routes();
  register_process_routes();
  register_browser_routes();
  register_vscode_routes();
  register_ws_routes();
  register_quic_routes();
  register_certificate_routes();
  register_proxy_routes();
  register_admin_routes();
  register_update_routes();
  install_static();
  return true;
}

int Application::run() {
  uvcpp::uvcpp_set_threadpool_size(0);
  if (options_.self_check) return self_check();
  if (!initialize()) return 1;

  const int rc = app_.start();
  if (rc != 0) {
    std::fprintf(stderr, "uvscope: failed to listen on %s:%d: %s\n", options_.host.c_str(),
                 options_.port, uv_error_string(rc).c_str());
    return 1;
  }

  g_signal_stop = 0;
  std::signal(SIGINT, handle_stop_signal);
  std::signal(SIGTERM, handle_stop_signal);
  std::thread watcher([] {
    while (g_signal_stop == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
  });
  watcher.detach();

  const bool tls = !options_.tls_cert.empty();
  const std::string url = std::string(tls ? "https://" : "http://") + host_for_url(options_.host) +
                          ":" + std::to_string(app_.bound_port());
  std::printf("uvscope %s\n", UVSCOPE_VERSION);
  std::printf("  workbench : %s\n", url.c_str());
  std::printf("  data      : %s\n", store_.database_path().string().c_str());
  std::printf("  web root  : %s\n", web_root_.c_str());
  std::printf("  libuvcpp  : %s\n", uvcpp::version_string());
  std::printf("  engine    : libuv %s\n", libuv_version_string().c_str());
  std::fflush(stdout);
  if (options_.open_browser) open_browser(url);

  // The app runs its loop on a background thread. Wake periodically to notice
  // a signal and to run the optional GitHub release check without blocking the
  // control plane.
  auto next_update = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (app_.running() && g_signal_stop == 0) {
    if (std::chrono::steady_clock::now() >= next_update) {
      const bool auto_update = store_.setting("update.auto", "1") == "1";
      if (auto_update) {
        if (update_thread_.joinable()) update_thread_.join();
        update_thread_ = std::thread([this] {
          try {
            update_payload();
          } catch (...) {
            // A release check is best-effort; never terminate the daemon.
          }
        });
      }
      const int hours = std::max(1, std::atoi(store_.setting("update.interval", "24").c_str()));
      next_update = std::chrono::steady_clock::now() + std::chrono::hours(hours);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }

  if (supervisor_) supervisor_->stop();

  app_.stop();

  app_.join();

  if (supervisor_) supervisor_.reset();
  if (update_thread_.joinable()) update_thread_.join();
  if (proxies_) proxies_->stop_all();
  if (downloads_) downloads_.reset();
  if (ws_) ws_.reset();
  if (quic_) quic_.reset();
  store_.close();
  return 0;
}

// ---------------------------------------------------------------------------
// Middleware
// ---------------------------------------------------------------------------
void Application::reload_routing() {
  auto snapshot = std::make_shared<RoutingSnapshot>();
  snapshot->groups = builtin_address_groups();
  for (auto& group : store_.address_groups()) {
    snapshot->groups.push_back(std::move(group));
  }
  snapshot->config = store_.routing_config();
  std::lock_guard<std::mutex> lock(routing_mutex_);
  routing_snapshot_ = std::move(snapshot);
}

Socks5RoutePlan Application::route_plan_for(const std::string& host, int port) {
  (void)port;
  Socks5RoutePlan plan;
  std::shared_ptr<const RoutingSnapshot> snapshot;
  {
    std::lock_guard<std::mutex> lock(routing_mutex_);
    snapshot = routing_snapshot_;
  }
  if (!snapshot) return plan;

  RoutingProxy proxy;
  IpAddress ip;
  std::string parse_error;
  if (parse_ip_address(host, &ip, &parse_error)) {
    const RouteDecision decision =
        route_decide(snapshot->config, snapshot->groups, ip);
    if (decision.action != "proxy") return plan;
    proxy = decision.proxy;
  } else {
    // The rules match addresses only; a domain target can only follow the
    // default action. The proxy still resolves the name (ATYP=DOMAIN).
    if (snapshot->config.defaultAction != "proxy") return plan;
    proxy = snapshot->config.defaultProxy;
  }

  // Only SOCKS5 upstreams exist today. An HTTP upstream must fail loudly: a
  // quiet direct dial would leak the very traffic the rule wanted proxied.
  if (proxy.protocol != "socks5" || proxy.host.empty() || proxy.port <= 0) {
    plan.deny = true;
    return plan;
  }
  plan.upstream = true;
  plan.host = proxy.host;
  plan.port = proxy.port;
  plan.username = proxy.username;
  if (!proxy.passwordEnc.empty()) {
    std::string password;
    if (!secrets_ || !secrets_->decrypt(proxy.passwordEnc, &password, nullptr)) {
      plan.upstream = false;
      plan.deny = true;
      return plan;
    }
    plan.password = std::move(password);
  }
  return plan;
}

void Application::register_middleware() {
  app_.use([](uvcpp::uvcpp_web_request&, uvcpp::uvcpp_web_response& resp,
              uvcpp::uvcpp_web_next next) {
    resp.set_header("x-content-type-options", "nosniff");
    resp.set_header("x-frame-options", "DENY");
    resp.set_header("referrer-policy", "no-referrer");
    resp.set_header("permissions-policy", "camera=(), microphone=(), geolocation=()");
    resp.set_header("content-security-policy",
                    // User-authored pre/post-request scripts run through new Function(), so the
    // SPA needs 'unsafe-eval'. Everything else stays same-origin only. HTTPS frames are
                    // allowed for the embedded code-server app.
                    "default-src 'self'; script-src 'self' 'unsafe-eval'; style-src 'self' 'unsafe-inline'; "
                    "img-src 'self' data: blob: http: https:; "
                    "media-src 'self' data: blob: http: https:; "
                    "font-src 'self' data:; connect-src 'self' ws: wss: http: https:; "
                    "frame-src 'self' blob: https:; frame-ancestors 'none'; base-uri 'self'; "
                    "form-action 'self' https:");
    next();
  });
}

void Application::install_static() {
  uvcpp::uvcpp_web_static_options opts;
  opts.spa_fallback = true;
  opts.spa_file = "index.html";
  opts.range = true;
  opts.etag = true;
  opts.last_modified = true;
  opts.cache_control = "no-cache";
  opts.max_file_size = 64 * 1024 * 1024;
  if (std::filesystem::exists(std::filesystem::path(web_root_) / "index.html")) {
    app_.serve_static("/", web_root_, opts);
  } else {
    app_.get("/", [this](uvcpp::uvcpp_web_request&, uvcpp::uvcpp_web_response& resp,
                         uvcpp::uvcpp_web_next) {
      resp.status(503).html(
          "<!doctype html><meta charset=utf-8><title>uvscope</title>"
          "<style>body{font:16px/1.6 system-ui;background:#0d1117;color:#e6edf3;padding:3rem}"
          "code{background:#161b22;padding:.2em .4em;border-radius:4px}</style>"
          "<h1>uvscope</h1><p>The frontend bundle was not found.</p>"
          "<p>Build it with <code>npm --prefix web ci && npm --prefix web run build</code>, "
          "or pass <code>--web-root</code>.</p><p>API health: <code>/api/health</code></p>");
      resp.end();
    });
  }
  app_.any("/api/*path", [](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                            uvcpp::uvcpp_web_next) {
    send_error(resp, 404, "API route not found: " + req.path(), "not_found");
  });
  app_.any("/api", [](uvcpp::uvcpp_web_request&, uvcpp::uvcpp_web_response& resp,
                      uvcpp::uvcpp_web_next) {
    send_error(resp, 404, "API route not found", "not_found");
  });
}

// ---------------------------------------------------------------------------
// Public routes
// ---------------------------------------------------------------------------
void Application::register_public_routes() {
  app_.get("/api/health", [this](uvcpp::uvcpp_web_request&, uvcpp::uvcpp_web_response& resp,
                                 uvcpp::uvcpp_web_next) {
    send_ok(resp, {{"name", "uvscope"},
                   {"version", UVSCOPE_VERSION},
                   {"libuvcpp", uvcpp::version_string()},
                   {"uptimeSeconds",
                    std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - started_)
                        .count()},
                   {"setupRequired", !store_.initialized()},
                   {"capabilities",
                    {{"http2", UVCPP_NGHTTP2_ENABLE != 0},
                     {"http3", UVCPP_HTTP3_ENABLE != 0},
                     {"quic", UVCPP_QUIC_ENABLE != 0},
                     {"brotli", UVCPP_BROTLI_ENABLE != 0}}}});
  });

  app_.get("/api/setup/status", [this](uvcpp::uvcpp_web_request&, uvcpp::uvcpp_web_response& resp,
                                       uvcpp::uvcpp_web_next) {
    const bool initialized = store_.initialized();
    send_json(resp, 200,
              {{"ok", true},
               {"initialized", initialized},
               {"setupRequired", !initialized},
               {"version", UVSCOPE_VERSION},
               {"libuvcpp", uvcpp::version_string()},
               {"dataDir", store_.database_path().parent_path().string()}});
  });

  app_.post("/api/setup/init", [this](uvcpp::uvcpp_web_request& req,
                                      uvcpp::uvcpp_web_response& resp,
                                      uvcpp::uvcpp_web_next) {
    if (store_.initialized()) {
      send_error(resp, 409, "uvscope is already initialized", "already_initialized");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string username = string_field(*body, "username");
    const std::string password = string_field(*body, "password");
    if (username.empty() || password.empty()) {
      send_error(resp, 400, "username and password are required", "bad_request");
      return;
    }
    std::string error;
    if (!store_.initialize_admin(username, password, &error)) {
      send_error(resp, 400, error, "setup_failed");
      return;
    }
    const auto user = store_.user_by_username(username);
    if (!user) {
      send_error(resp, 500, "administrator created but could not be reloaded");
      return;
    }
    audit_event(store_, req, *user, "setup.init", username,
                "initial administrator created");
    const std::string token = store_.create_session(user->id);
    Auth::set_cookie(resp, token, 7 * 24 * 60 * 60, !options_.tls_cert.empty());
    store_.set_last_login(user->id);
    send_json(resp, 200, {{"ok", true}, {"user", user_json(*user)},
                          {"modules", store_.module_states()},
                          {"permissions", auth_permissions(*user)}});
  });

  app_.post("/api/auth/login", [this](uvcpp::uvcpp_web_request& req,
                                      uvcpp::uvcpp_web_response& resp,
                                      uvcpp::uvcpp_web_next) {
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string username = string_field(*body, "username");
    const std::string password = string_field(*body, "password");
    if (username.empty() || password.empty()) {
      send_error(resp, 400, "username and password are required", "bad_request");
      return;
    }
    std::string error;
    const auto user = store_.verify_login(username, password, &error);
    if (!user) {
      audit_event(store_, req, username, "auth.login_failed", username,
                  "invalid credentials");
      send_error(resp, 401, "invalid username or password", "invalid_credentials");
      return;
    }
    audit_event(store_, req, *user, "auth.login", username, "");
    // One live workbench session per account: a new sign-in invalidates the
    // previous browser's session cookie. Desktop/browser state itself is kept
    // by its own per-user stores and the browser agent.
    store_.delete_sessions_for_user(user->id);
    const std::string token = store_.create_session(user->id);
    Auth::set_cookie(resp, token, 7 * 24 * 60 * 60, !options_.tls_cert.empty());
    store_.set_last_login(user->id);
    send_json(resp, 200, {{"ok", true}, {"user", user_json(*user)},
                          {"modules", store_.module_states()},
                          {"permissions", auth_permissions(*user)}});
  });
}

// ---------------------------------------------------------------------------
// Authenticated routes
// ---------------------------------------------------------------------------
void Application::register_auth_routes() {
  app_.post("/api/auth/logout", [this](uvcpp::uvcpp_web_request& req,
                                       uvcpp::uvcpp_web_response& resp,
                                       uvcpp::uvcpp_web_next) {
    const auto current = auth_.current(req);
    if (current) {
      audit_event(store_, req, current->user, "auth.logout", current->user.username, "");
    }
    const std::string token = session_token(req);
    if (!token.empty()) store_.delete_session(token);
    Auth::clear_cookie(resp);
    send_ok(resp);
  });

  app_.get("/api/auth/me", [this](uvcpp::uvcpp_web_request& req,
                                  uvcpp::uvcpp_web_response& resp,
                                  uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "dashboard");
    if (!principal) return;
    send_json(resp, 200,
              {{"ok", true},
               {"user", user_json(principal->user)},
               {"modules", store_.module_states()},
               {"permissions", auth_permissions(principal->user)}});
  });

  app_.get("/api/auth/sessions", [this](uvcpp::uvcpp_web_request& req,
                                         uvcpp::uvcpp_web_response& resp,
                                         uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "dashboard");
    if (!principal) return;
    const std::string token = session_token(req);
    const std::string current = token.empty() ? std::string() : sha256_hex(token);
    const bool admin = principal->user.role == "admin";
    nlohmann::json sessions = nlohmann::json::array();
    for (const auto& info : store_.active_sessions()) {
      if (!admin && info.user_id != principal->user.id) continue;
      sessions.push_back({{"id", info.id},
                          {"userId", info.user_id},
                          {"username", info.username},
                          {"role", info.role},
                          {"createdAt", info.created_at},
                          {"expiresAt", info.expires_at},
                          {"current", info.id == current}});
    }
    send_json(resp, 200, {{"ok", true}, {"sessions", sessions}});
  });

  app_.del("/api/auth/sessions/:id", [this](uvcpp::uvcpp_web_request& req,
                                            uvcpp::uvcpp_web_response& resp,
                                            uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "dashboard");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (id == nullptr || id->empty()) {
      send_error(resp, 400, "session id is required", "bad_request");
      return;
    }
    const auto sessions = store_.active_sessions();
    const auto target = std::find_if(
        sessions.begin(), sessions.end(),
        [&id](const SessionInfo& info) { return info.id == *id; });
    if (target == sessions.end() ||
        (principal->user.role != "admin" &&
         target->user_id != principal->user.id)) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    const std::string username = target->username;
    store_.delete_session_by_hash(*id);
    audit_event(store_, req, principal->user, "auth.session_revoke", username, "");
    send_ok(resp);
  });

  app_.post("/api/auth/password", [this](uvcpp::uvcpp_web_request& req,
                                         uvcpp::uvcpp_web_response& resp,
                                         uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "dashboard");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string old_password = string_field(*body, "currentPassword");
    const std::string new_password = string_field(*body, "newPassword");
    std::string error;
    if (!store_.verify_login(principal->user.username, old_password, &error)) {
      send_error(resp, 400, "current password is incorrect", "invalid_credentials");
      return;
    }
    if (!store_.change_password(principal->user.id, new_password, &error)) {
      send_error(resp, 400, error, "password_change_failed");
      return;
    }
    audit_event(store_, req, principal->user, "auth.password",
                principal->user.username, "sessions rotated");
    store_.delete_sessions_for_user(principal->user.id);
    const std::string token = store_.create_session(principal->user.id);
    Auth::set_cookie(resp, token, 7 * 24 * 60 * 60, !options_.tls_cert.empty());
    send_ok(resp);
  });
}

nlohmann::json Application::user_json(const User& user) const {
  return {{"id", user.id},
          {"username", user.username},
          {"role", user.role},
          {"roleDescription", role_permission_summary(user.role)},
          {"enabled", user.enabled},
          {"createdAt", user.created_at},
          {"lastLogin", user.last_login},
          {"permissions", capability_effective_json(user)},
          {"permissionOverrides", user.permissions},
          {"fileRoots", user.file_roots}};
}

// ---------------------------------------------------------------------------
// Dashboard / history
// ---------------------------------------------------------------------------
void Application::register_dashboard_routes() {
  app_.get("/api/dashboard", [this](uvcpp::uvcpp_web_request& req,
                                    uvcpp::uvcpp_web_response& resp,
                                    uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "dashboard");
    if (!principal) return;
    const auto recent = store_.history("", 24);
    nlohmann::json activity = nlohmann::json::array();
    std::map<std::string, std::int64_t> counts;
    for (const auto& item : recent) {
      counts[item.kind] += 1;
      activity.push_back({{"id", item.id},
                          {"kind", item.kind},
                          {"summary", item.summary},
                          {"status", item.status},
                          {"httpStatus", item.http_status},
                          {"latencyMs", item.latency_ms},
                          {"sizeBytes", item.size_bytes},
                          {"createdAt", item.created_at}});
    }
    const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now() - started_)
                            .count();
    send_json(resp, 200,
              {{"ok", true},
               {"server",
                {{"version", UVSCOPE_VERSION},
                 {"libuvcpp", uvcpp::version_string()},
                 {"libuv", libuv_version_string()},
                 {"platform", platform_name()},
                 {"startedAt", started_at_},
                 {"uptimeSeconds", uptime},
                 {"host", options_.host},
                 {"port", options_.port},
                 {"tls", !options_.tls_cert.empty()},
                 {"dataDir", store_.database_path().parent_path().string()},
                 {"webRoot", web_root_},
                 {"rssKb", resident_memory_kb()}}},
               {"metrics",
                {{"httpRequests", metrics_.http_requests.load()},
                 {"httpErrors", metrics_.http_errors.load()},
                 {"tcpProbes", metrics_.tcp_probes.load()},
                 {"udpProbes", metrics_.udp_probes.load()},
                 {"tlsInspections", metrics_.tls_inspections.load()},
                 {"proxyRequests", proxies_ ? proxies_->total_requests() : 0},
                 {"proxyErrors", proxies_ ? proxies_->total_errors() : 0},
                 {"activeProxies", proxies_ ? proxies_->active_count() : 0},
                 {"users", store_.user_count()},
                 {"historyEntries", recent.size()}}},
               {"activityCounts", counts},
               {"modules", store_.module_states()},
               {"proxies", proxy_view()},
               {"recent", activity}});
  });

  app_.get("/api/history", [this](uvcpp::uvcpp_web_request& req,
                                  uvcpp::uvcpp_web_response& resp,
                                  uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "history.read");
    if (!principal) return;
    const std::string* kind = req.query("kind");
    const std::string* limit_text = req.query("limit");
    int limit = 100;
    if (limit_text != nullptr) {
      const int parsed = std::atoi(limit_text->c_str());
      if (parsed > 0) limit = parsed;
    }
    nlohmann::json entries = nlohmann::json::array();
    for (const auto& item : store_.history(kind ? *kind : std::string(), limit)) {
      nlohmann::json detail = nlohmann::json::parse(item.detail, nullptr, false);
      if (detail.is_discarded()) detail = nlohmann::json::object();
      entries.push_back({{"id", item.id},
                         {"kind", item.kind},
                         {"summary", item.summary},
                         {"status", item.status},
                         {"httpStatus", item.http_status},
                         {"latencyMs", item.latency_ms},
                         {"sizeBytes", item.size_bytes},
                         {"detail", detail},
                         {"createdAt", item.created_at}});
    }
    send_json(resp, 200, {{"ok", true}, {"entries", entries}});
  });

  app_.del("/api/history", [this](uvcpp::uvcpp_web_request& req,
                                  uvcpp::uvcpp_web_response& resp,
                                  uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.reset");
    if (!principal) return;
    const std::string* kind = req.query("kind");
    std::string error;
    if (!store_.clear_history(kind ? *kind : std::string(), &error)) {
      send_error(resp, 500, error);
      return;
    }
    send_ok(resp);
  });
}

// ---------------------------------------------------------------------------
// Debug modules
// ---------------------------------------------------------------------------
void Application::register_debug_routes() {
  app_.post("/api/http/send", [this](uvcpp::uvcpp_web_request& req,
                                     uvcpp::uvcpp_web_response& resp,
                                     uvcpp::uvcpp_web_next next) {
    const auto principal = auth_.require_module(req, resp, "http", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string client_request_id = string_field(*body, "clientRequestId");
    if (!client_request_id.empty() &&
        (client_request_id.size() > 80 ||
         !std::all_of(client_request_id.begin(), client_request_id.end(),
                      [](unsigned char c) {
                        return std::isalnum(c) != 0 || c == '-' || c == '_' || c == '.';
                      }))) {
      send_error(resp, 400, "invalid clientRequestId", "bad_request");
      return;
    }

    HttpProbeInput input = http_input_field(*body);
    if (input.url.empty()) {
      send_error(resp, 400, "url is required", "bad_request");
      return;
    }
    std::string body_error;
    if (!decode_body(input, &input.body, &body_error)) {
      send_error(resp, 400, body_error, "bad_request");
      return;
    }

    std::string probe_key;
    if (!client_request_id.empty()) {
      probe_key = std::to_string(principal->user.id) + ":" + client_request_id;
      auto cancellation = std::make_shared<HttpProbeCancellation>();
      input.cancellation = cancellation;
      bool duplicate = false;
      {
        std::lock_guard<std::mutex> lock(http_probes_mutex_);
        duplicate = http_probes_.find(probe_key) != http_probes_.end();
        if (!duplicate) {
          http_probes_.emplace(probe_key,
                               ActiveHttpProbe{principal->user.id, cancellation});
        }
      }
      if (duplicate) {
        send_error(resp, 409, "request id is already in use", "conflict");
        return;
      }
    }

    const bool queued = post_job(
        [input] { return JobResult{200, run_http_probe(input)}; }, &resp, next,
        [this, user = principal->user, probe_key](JobResult& result) {
          if (!probe_key.empty()) {
            std::lock_guard<std::mutex> lock(http_probes_mutex_);
            http_probes_.erase(probe_key);
          }
          if (result.body.value("cancelled", false)) return;
          const bool ok = result.body.value("ok", false);
          if (ok) {
            metrics_.http_requests.fetch_add(1);
          } else {
            metrics_.http_errors.fetch_add(1);
          }
          const std::string summary =
              result.body.value("request", nlohmann::json::object()).value("method", std::string("HTTP")) +
              " " + result.body.value("request", nlohmann::json::object()).value("url", std::string());
          Principal owner;
          owner.user = user;
          add_history(owner, "http", summary, result.body);
        });
    if (!queued && !probe_key.empty()) {
      std::lock_guard<std::mutex> lock(http_probes_mutex_);
      http_probes_.erase(probe_key);
    }
  });

  app_.post("/api/http/cancel", [this](uvcpp::uvcpp_web_request& req,
                                       uvcpp::uvcpp_web_response& resp,
                                       uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "http", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string request_id = string_field(*body, "requestId");
    if (request_id.empty() || request_id.size() > 80 ||
        !std::all_of(request_id.begin(), request_id.end(),
                     [](unsigned char c) {
                       return std::isalnum(c) != 0 || c == '-' || c == '_' || c == '.';
                     })) {
      send_error(resp, 400, "invalid requestId", "bad_request");
      return;
    }
    const std::string key = std::to_string(principal->user.id) + ":" + request_id;
    std::shared_ptr<HttpProbeCancellation> cancellation;
    {
      std::lock_guard<std::mutex> lock(http_probes_mutex_);
      auto it = http_probes_.find(key);
      if (it != http_probes_.end()) cancellation = it->second.cancellation;
    }
    if (cancellation) cancellation->cancel();
    send_json(resp, 200, {{"ok", true}, {"cancelled", cancellation != nullptr}});
  });

  app_.get("/api/http/workspace", [this](uvcpp::uvcpp_web_request& req,
                                            uvcpp::uvcpp_web_response& resp,
                                            uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "http", "debug");
    if (!principal) return;
    const auto parsed = nlohmann::json::parse(
        store_.setting("http.workspace", R"({"environments":[],"activeEnvironmentId":"","collections":[]})"),
        nullptr, false);
    if (!parsed.is_object()) {
      send_json(resp, 200, {{"ok", true},
                            {"workspace", {{"environments", nlohmann::json::array()},
                                           {"activeEnvironmentId", ""},
                                           {"collections", nlohmann::json::array()}}}});
      return;
    }
    send_json(resp, 200, {{"ok", true}, {"workspace", parsed}});
  });

  app_.put("/api/http/workspace", [this](uvcpp::uvcpp_web_request& req,
                                          uvcpp::uvcpp_web_response& resp,
                                          uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "http", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    std::string error;
    if (!validate_workspace(*body, &error)) {
      send_error(resp, 400, error, "bad_request");
      return;
    }
    if (!store_.set_setting("http.workspace", body->dump(), &error)) {
      send_error(resp, 500, error, "workspace_save_failed");
      return;
    }
    audit_event(store_, req, principal->user, "http.workspace", "", "");
    send_json(resp, 200, {{"ok", true}, {"workspace", *body}});
  });

  app_.post("/api/http/download", [this](uvcpp::uvcpp_web_request& req,
                                         uvcpp::uvcpp_web_response& resp,
                                         uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "http", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    HttpProbeInput input = http_input_field(*body);
    if (input.url.empty()) {
      send_error(resp, 400, "url is required", "bad_request");
      return;
    }
    std::string body_error;
    if (!decode_body(input, &input.body, &body_error)) {
      send_error(resp, 400, body_error, "bad_request");
      return;
    }
    if (!downloads_) {
      send_error(resp, 503, "downloads are unavailable", "unavailable");
      return;
    }
    std::string error;
    const std::string id = downloads_->start(input, principal->user.id, &error);
    if (id.empty()) {
      send_error(resp, 400, error.empty() ? "could not start download" : error,
                 "download_failed");
      return;
    }
    DownloadSnapshot snapshot;
    downloads_->snapshot(id, principal->user.id, principal->user.role == "admin", &snapshot);
    send_json(resp, 200, {{"ok", true}, {"download", download_json(snapshot)}});
  });

  app_.get("/api/http/download/:id", [this](uvcpp::uvcpp_web_request& req,
                                            uvcpp::uvcpp_web_response& resp,
                                            uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "http", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    DownloadSnapshot snapshot;
    if (!id || !downloads_ ||
        !downloads_->snapshot(*id, principal->user.id, principal->user.role == "admin",
                              &snapshot)) {
      send_error(resp, 404, "download not found", "not_found");
      return;
    }
    send_json(resp, 200, {{"ok", true}, {"download", download_json(snapshot)}});
  });

  app_.del("/api/http/download/:id", [this](uvcpp::uvcpp_web_request& req,
                                            uvcpp::uvcpp_web_response& resp,
                                            uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "http", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    std::string error;
    if (!id || !downloads_ ||
        !downloads_->cancel(*id, principal->user.id, principal->user.role == "admin",
                            &error)) {
      send_error(resp, 404, error.empty() ? "download not found" : error, "not_found");
      return;
    }
    send_json(resp, 200, {{"ok", true}});
  });

  app_.post("/api/http/download/:id/resume",
            [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                   uvcpp::uvcpp_web_next) {
              const auto principal = auth_.require_module(req, resp, "http", "debug");
              if (!principal) return;
              const std::string* id = req.param("id");
              std::string error;
              if (!id || !downloads_ ||
                  !downloads_->resume(*id, principal->user.id,
                                      principal->user.role == "admin", &error)) {
                const bool missing = !id || !downloads_ || error == "download not found";
                send_error(resp, missing ? 404 : 409,
                           error.empty() ? "download not found" : error,
                           missing ? "not_found" : "not_resumable");
                return;
              }
              DownloadSnapshot snapshot;
              downloads_->snapshot(*id, principal->user.id,
                                   principal->user.role == "admin", &snapshot);
              send_json(resp, 200, {{"ok", true}, {"download", download_json(snapshot)}});
            });

  // Public by unguessable token, like /preview/:id. Always an attachment with
  // a generic content type: serving target HTML inline on the uvscope origin
  // would let it run with the workbench's cookies.
  app_.get("/download/:id", [this](uvcpp::uvcpp_web_request& req,
                                   uvcpp::uvcpp_web_response& resp,
                                   uvcpp::uvcpp_web_next) {
    const std::string* id = req.param("id");
    const auto file = id && downloads_ ? downloads_->file(*id) : std::nullopt;
    if (!file) {
      resp.status(404).body("download not found or not ready", "text/plain; charset=utf-8");
      resp.end();
      return;
    }
    // The staged file is complete; a resumed transfer may have last seen 206,
    // but serving the whole file is a normal 200.
    resp.status(200)
        .set_header("content-type", "application/octet-stream")
        .set_header("content-disposition",
                    "attachment; filename=\"" + file->filename + "\"")
        .set_header("cache-control", "no-store")
        .set_header("x-content-type-options", "nosniff");
    resp.send_file(file->path.string(), file->bytes);
  });

  app_.post("/api/tcp/probe", [this](uvcpp::uvcpp_web_request& req,
                                     uvcpp::uvcpp_web_response& resp,
                                     uvcpp::uvcpp_web_next next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    TcpProbeInput input;
    input.host = string_field(*body, "host");
    input.port = int_field(*body, "port", 0);
    input.payload = string_field(*body, "payload");
    input.encoding = string_field(*body, "encoding", "text");
    input.connect_timeout_ms = int_field(*body, "connectTimeoutMs", 8000);
    input.read_timeout_ms = int_field(*body, "readTimeoutMs", 3000);
    input.proxy = proxy_field(*body);
    if (input.host.empty() || input.port <= 0) {
      send_error(resp, 400, "host and port are required", "bad_request");
      return;
    }
    post_job(
        [input] { return JobResult{200, run_tcp_probe(input)}; }, &resp, next,
        [this, principal](JobResult& result) {
          metrics_.tcp_probes.fetch_add(1);
          add_history(*principal, "tcp",
                      "TCP " + result.body.value("host", std::string()) + ":" +
                          std::to_string(result.body.value("port", 0)),
                      result.body);
        });
  });

  app_.post("/api/udp/probe", [this](uvcpp::uvcpp_web_request& req,
                                     uvcpp::uvcpp_web_response& resp,
                                     uvcpp::uvcpp_web_next next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    UdpProbeInput input;
    input.host = string_field(*body, "host");
    input.port = int_field(*body, "port", 0);
    input.payload = string_field(*body, "payload");
    input.encoding = string_field(*body, "encoding", "text");
    input.timeout_ms = int_field(*body, "timeoutMs", 3000);
    input.proxy = proxy_field(*body);
    if (input.host.empty() || input.port <= 0) {
      send_error(resp, 400, "host and port are required", "bad_request");
      return;
    }
    post_job(
        [input] { return JobResult{200, run_udp_probe(input)}; }, &resp, next,
        [this, principal](JobResult& result) {
          metrics_.udp_probes.fetch_add(1);
          add_history(*principal, "udp",
                      "UDP " + result.body.value("host", std::string()) + ":" +
                          std::to_string(result.body.value("port", 0)),
                      result.body);
        });
  });

  app_.post("/api/tcp/sessions", [this](uvcpp::uvcpp_web_request& req,
                                        uvcpp::uvcpp_web_response& resp,
                                        uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    if (!transport_ || !transport_->available()) {
      send_error(resp, 503, "transport sessions are unavailable", "unavailable");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string host = string_field(*body, "host");
    const int port = int_field(*body, "port", 0);
    const int timeout_ms = int_field(*body, "connectTimeoutMs", 15000);
    if (host.empty() || port <= 0 || port > 65535) {
      send_error(resp, 400, "host and port are required", "bad_request");
      return;
    }
    std::string error;
    const auto result = transport_->create_tcp_session(host, port, timeout_ms,
                                                       proxy_field(*body), &error);
    if (!result.value("ok", false)) {
      send_error(resp, 400, error.empty() ? "could not create session" : error,
                 "session_failed");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.get("/api/tcp/sessions", [this](uvcpp::uvcpp_web_request& req,
                                       uvcpp::uvcpp_web_response& resp,
                                       uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    if (!transport_ || !transport_->available()) {
      send_error(resp, 503, "transport sessions are unavailable", "unavailable");
      return;
    }
    send_json(resp, 200, transport_->tcp_sessions());
  });

  app_.get("/api/tcp/sessions/:id", [this](uvcpp::uvcpp_web_request& req,
                                           uvcpp::uvcpp_web_response& resp,
                                           uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !transport_ || !transport_->available()) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    const auto result = transport_->tcp_session(*id);
    if (!result.value("ok", false)) {
      send_error(resp, 404, result.value("error", std::string("session not found")),
                 "not_found");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.get("/api/tcp/sessions/:id/events", [this](uvcpp::uvcpp_web_request& req,
                                                  uvcpp::uvcpp_web_response& resp,
                                                  uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !transport_ || !transport_->available()) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    std::uint64_t after = 0;
    if (const std::string* value = req.query("after")) {
      after = std::strtoull(value->c_str(), nullptr, 10);
    }
    int limit = 200;
    if (const std::string* value = req.query("limit")) {
      limit = std::atoi(value->c_str());
    }
    const auto result = transport_->tcp_session_events(*id, after, limit);
    if (!result.value("ok", false)) {
      send_error(resp, 404, result.value("error", std::string("session not found")),
                 "not_found");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.post("/api/tcp/sessions/:id/send", [this](uvcpp::uvcpp_web_request& req,
                                                 uvcpp::uvcpp_web_response& resp,
                                                 uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !transport_ || !transport_->available()) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    std::string error;
    if (!transport_->tcp_send(*id, string_field(*body, "payload"),
                              string_field(*body, "encoding", "text"), &error)) {
      send_error(resp, 400, error, "send_failed");
      return;
    }
    send_json(resp, 200, {{"ok", true}});
  });

  app_.del("/api/tcp/sessions/:id", [this](uvcpp::uvcpp_web_request& req,
                                           uvcpp::uvcpp_web_response& resp,
                                           uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !transport_ || !transport_->available()) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    std::string error;
    if (!transport_->tcp_close(*id, &error)) {
      send_error(resp, error == "session not found" ? 404 : 400, error,
                 error == "session not found" ? "not_found" : "close_failed");
      return;
    }
    send_json(resp, 200, {{"ok", true}});
  });

  app_.get("/api/transport/listeners", [this](uvcpp::uvcpp_web_request& req,
                                              uvcpp::uvcpp_web_response& resp,
                                              uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    if (!transport_ || !transport_->available()) {
      send_error(resp, 503, "transport listeners are unavailable", "unavailable");
      return;
    }
    send_json(resp, 200, transport_->listeners());
  });

  app_.post("/api/transport/listeners", [this](uvcpp::uvcpp_web_request& req,
                                               uvcpp::uvcpp_web_response& resp,
                                               uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    if (!transport_ || !transport_->available()) {
      send_error(resp, 503, "transport listeners are unavailable", "unavailable");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    ListenerConfig config;
    config.id = make_id();
    config.transport = lower(string_field(*body, "transport", "tcp"));
    parse_listener_fields(*body, &config);
    config.created_at = now_iso8601();
    if ((config.transport != "tcp" && config.transport != "udp") ||
        config.host.empty() || config.port <= 0 || config.port > 65535) {
      send_error(resp, 400, "transport, host and port are required", "bad_request");
      return;
    }
    normalize_listener_config(&config);
    std::string error;
    if (!validate_listener_config(config, &error)) {
      send_error(resp, 400, error, "listener_failed");
      return;
    }
    if (!config.cert_id.empty() &&
        (!certificates_ || !certificates_->exists(config.cert_id))) {
      send_error(resp, 400, "certificate not found", "invalid_certificate");
      return;
    }
    if (!transport_->add_listener(config, &error)) {
      send_error(resp, 400, error, "listener_failed");
      return;
    }
    if (!store_.save_listener(config, &error)) {
      transport_->remove_listener(config.id, nullptr);
      send_error(resp, 500, error, "persist_failed");
      return;
    }
    const bool started = bool_field(*body, "start", true);
    if (started) {
      if (!transport_->start_listener(config.id, &error)) {
        transport_->remove_listener(config.id, nullptr);
        store_.delete_listener(config.id, nullptr);
        send_error(resp, 400, error, "listener_failed");
        return;
      }
    }
    supervise_listener(config, started);
    send_json(resp, 200, {{"ok", true}, {"listener", config.id}});
  });

  app_.patch("/api/transport/listeners/:id", [this](uvcpp::uvcpp_web_request& req,
                                                    uvcpp::uvcpp_web_response& resp,
                                                    uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    if (!transport_ || !transport_->available()) {
      send_error(resp, 503, "transport listeners are unavailable", "unavailable");
      return;
    }
    const std::string* id = req.param("id");
    if (!id) {
      send_error(resp, 404, "listener not found", "not_found");
      return;
    }
    const auto existing = store_.listener(*id);
    if (!existing) {
      send_error(resp, 404, "listener not found", "not_found");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    ListenerConfig config = *existing;
    if (body->contains("name")) config.name = string_field(*body, "name");
    if (body->contains("forwardHost")) config.forward_host = string_field(*body, "forwardHost");
    if (body->contains("forwardPort")) config.forward_port = int_field(*body, "forwardPort", 0);
    if (body->contains("sniff")) config.sniff = bool_field(*body, "sniff", config.sniff);
    if (body->contains("intercept")) config.intercept = string_field(*body, "intercept");
    if (body->contains("cacheLimitBytes")) {
      config.cache_limit_bytes = int_field(*body, "cacheLimitBytes", config.cache_limit_bytes);
    }
    if (body->contains("autoStart")) {
      config.auto_start = bool_field(*body, "autoStart", config.auto_start);
    }
    if (body->contains("isolated")) {
      config.isolated = bool_field(*body, "isolated", config.isolated);
    }
    const bool has_cert_fields =
        body->contains("certId") || body->contains("certPem") || body->contains("keyPem");
    if (has_cert_fields) {
      const bool gives_pem = body->contains("certPem") || body->contains("keyPem");
      if (gives_pem) {
        if (!body->contains("certPem") || !body->contains("keyPem")) {
          send_error(resp, 400, "certPem and keyPem must be provided together",
                     "listener_failed");
          return;
        }
        config.cert_pem = string_field(*body, "certPem");
        config.key_pem = string_field(*body, "keyPem");
        if (config.cert_pem.empty() && config.key_pem.empty()) {
          config.has_custom_cert = false;
        } else {
          config.has_custom_cert = true;
          if (!body->contains("certId")) config.cert_id.clear();
        }
      }
      if (body->contains("certId")) {
        config.cert_id = string_field(*body, "certId");
        if (!config.cert_id.empty() && !gives_pem) {
          config.cert_pem.clear();
          config.key_pem.clear();
          config.has_custom_cert = false;
        }
      }
    }
    normalize_listener_config(&config);
    std::string error;
    if (!validate_listener_config(config, &error)) {
      send_error(resp, 400, error, "listener_failed");
      return;
    }
    if (!config.cert_id.empty() &&
        (!certificates_ || !certificates_->exists(config.cert_id))) {
      send_error(resp, 400, "certificate not found", "invalid_certificate");
      return;
    }
    const bool was_running = transport_->listener_running(*id);
    const bool desired_old = supervisor_desired(supervisor_.get(), *id, was_running);
    const bool should_run = was_running || desired_old;
    if (supervisor_ && was_running) supervisor_->set_desired(*id, false);
    if (was_running) {
      if (!transport_->stop_listener(*id, &error)) {
        if (supervisor_) supervise_listener(*existing, desired_old);
        send_error(resp, 400, error, "listener_failed");
        return;
      }
    }
    if (!transport_->add_listener(config, &error)) {
      if (was_running) {
        transport_->add_listener(*existing, nullptr);
        transport_->start_listener(*id, nullptr);
      }
      if (supervisor_) supervise_listener(*existing, desired_old);
      send_error(resp, 400, error, "listener_failed");
      return;
    }
    if (!store_.save_listener(config, &error)) {
      transport_->add_listener(*existing, nullptr);
      if (was_running) transport_->start_listener(*id, nullptr);
      if (supervisor_) supervise_listener(*existing, desired_old);
      send_error(resp, 500, error, "persist_failed");
      return;
    }
    if (should_run) {
      if (!transport_->start_listener(*id, &error)) {
        // Roll back to the last working configuration when a running listener
        // cannot be restarted with the requested fields.
        transport_->stop_listener(*id, nullptr);
        transport_->add_listener(*existing, nullptr);
        store_.save_listener(*existing, nullptr);
        if (was_running) transport_->start_listener(*id, nullptr);
        if (supervisor_) supervise_listener(*existing, desired_old);
        send_error(resp, 400, error, "listener_failed");
        return;
      }
    }
    if (supervisor_) supervise_listener(config, should_run);
    send_json(resp, 200, {{"ok", true}, {"listener", *id}});
  });
  app_.post("/api/transport/listeners/:id/start", [this](uvcpp::uvcpp_web_request& req,
                                                         uvcpp::uvcpp_web_response& resp,
                                                         uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    std::string error;
    if (!id || !transport_ || !transport_->start_listener(*id, &error)) {
      send_error(resp, 400, error.empty() ? "listener not found" : error, "listener_failed");
      return;
    }
    if (supervisor_) supervisor_->set_desired(*id, true);
    send_json(resp, 200, {{"ok", true}});
  });

  app_.post("/api/transport/listeners/:id/stop", [this](uvcpp::uvcpp_web_request& req,
                                                        uvcpp::uvcpp_web_response& resp,
                                                        uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    std::string error;
    if (!id || !transport_ || !transport_->stop_listener(*id, &error)) {
      send_error(resp, 400, error.empty() ? "listener not found" : error, "listener_failed");
      return;
    }
    // Clear the desired state first so the watchdog does not start it again.
    if (supervisor_) supervisor_->set_desired(*id, false);
    send_json(resp, 200, {{"ok", true}});
  });

  app_.del("/api/transport/listeners/:id", [this](uvcpp::uvcpp_web_request& req,
                                                  uvcpp::uvcpp_web_response& resp,
                                                  uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    // Unregister first: otherwise the watchdog can restart the runtime between
    // remove and unregister.
    if (id && supervisor_) supervisor_->unregister_service(*id);
    if (!id || !transport_ || !transport_->remove_listener(*id, nullptr)) {
      send_error(resp, 404, "listener not found", "not_found");
      return;
    }
    store_.delete_listener(*id, nullptr);
    if (traffic_hub_) {
      traffic_hub_->close_listener(*id, "listener deleted");
    }
    send_json(resp, 200, {{"ok", true}});
  });

  app_.get("/api/transport/listeners/:id", [this](uvcpp::uvcpp_web_request& req,
                                                 uvcpp::uvcpp_web_response& resp,
                                                 uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !transport_) {
      send_error(resp, 404, "listener not found", "not_found");
      return;
    }
    const auto result = transport_->listener(*id);
    if (!result.value("ok", false)) {
      send_error(resp, 404, result.value("error", std::string("listener not found")), "not_found");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.get("/api/transport/listeners/:id/events", [this](uvcpp::uvcpp_web_request& req,
                                                         uvcpp::uvcpp_web_response& resp,
                                                         uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !transport_) {
      send_error(resp, 404, "listener not found", "not_found");
      return;
    }
    std::uint64_t after = 0;
    if (const std::string* value = req.query("after")) after = std::strtoull(value->c_str(), nullptr, 10);
    int limit = 200;
    if (const std::string* value = req.query("limit")) limit = std::atoi(value->c_str());
    const auto result = transport_->listener_events(*id, after, limit);
    if (!result.value("ok", false)) {
      send_error(resp, 404, result.value("error", std::string("listener not found")), "not_found");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.get("/api/transport/listeners/:id/sessions", [this](uvcpp::uvcpp_web_request& req,
                                                           uvcpp::uvcpp_web_response& resp,
                                                           uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !transport_) {
      send_error(resp, 404, "listener not found", "not_found");
      return;
    }
    const auto result = transport_->listener_sessions(*id);
    if (!result.value("ok", false)) {
      send_error(resp, 404, result.value("error", std::string("listener not found")), "not_found");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.get("/api/transport/listeners/:id/sessions/:sid/events",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
             if (!principal) return;
             const std::string* id = req.param("id");
             const std::string* sid = req.param("sid");
             if (!id || !sid || !transport_) {
               send_error(resp, 404, "session not found", "not_found");
               return;
             }
             std::uint64_t after = 0;
             if (const std::string* value = req.query("after")) after = std::strtoull(value->c_str(), nullptr, 10);
             int limit = 200;
             if (const std::string* value = req.query("limit")) limit = std::atoi(value->c_str());
             const auto result = transport_->listener_session_events(*id, *sid, after, limit);
             if (!result.value("ok", false)) {
               send_error(resp, 404, result.value("error", std::string("session not found")), "not_found");
               return;
             }
             send_json(resp, 200, result);
           });

  app_.post("/api/transport/listeners/:id/send", [this](uvcpp::uvcpp_web_request& req,
                                                        uvcpp::uvcpp_web_response& resp,
                                                        uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !transport_) {
      send_error(resp, 404, "listener not found", "not_found");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    std::string error;
    if (!transport_->listener_send(*id, string_field(*body, "sessionId"),
                                   string_field(*body, "peerHost"),
                                   int_field(*body, "peerPort", 0),
                                   string_field(*body, "payload"),
                                   string_field(*body, "encoding", "text"), &error)) {
      send_error(resp, 400, error, "send_failed");
      return;
    }
    send_json(resp, 200, {{"ok", true}});
  });

  app_.del("/api/transport/listeners/:id/sessions/:sid",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
             if (!principal) return;
             const std::string* id = req.param("id");
             const std::string* sid = req.param("sid");
             std::string error;
             if (!id || !sid || !transport_ ||
                 !transport_->listener_close_session(*id, *sid, &error)) {
               send_error(resp, 400, error.empty() ? "session not found" : error, "close_failed");
               return;
             }
             send_json(resp, 200, {{"ok", true}});
           });

  app_.get("/api/transport/listeners/:id/traffic",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
             if (!principal) return;
             if (!transport_ || !transport_->available()) {
               send_error(resp, 503, "transport listeners are unavailable", "unavailable");
               return;
             }
             const std::string* id = req.param("id");
             if (!id) {
               send_error(resp, 404, "listener not found", "not_found");
               return;
             }
             std::uint64_t after = 0;
             if (const std::string* value = req.query("after")) {
               after = std::strtoull(value->c_str(), nullptr, 10);
             }
             int limit = 200;
             if (const std::string* value = req.query("limit")) {
               limit = std::atoi(value->c_str());
             }
             const auto result = transport_->listener_traffic(*id, after, limit);
             if (!result.value("ok", false)) {
               send_error(resp, 404,
                          result.value("error", std::string("listener not found")),
                          "not_found");
               return;
             }
             send_json(resp, 200, result);
           });

  app_.del("/api/transport/listeners/:id/traffic",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
             if (!principal) return;
             if (!transport_ || !transport_->available()) {
               send_error(resp, 503, "transport listeners are unavailable", "unavailable");
               return;
             }
             const std::string* id = req.param("id");
             std::string error;
             if (!id || !transport_->listener_clear_traffic(*id, &error)) {
               const bool not_found = error == "listener not found";
               send_error(resp, not_found ? 404 : 400,
                          error.empty() ? "listener not found" : error,
                          not_found ? "not_found" : "traffic_failed");
               return;
             }
             send_json(resp, 200, {{"ok", true}});
           });

  auto attach_traffic_ws = [this](uvcpp::uvcpp_web_ws_request& ws, auto* conn) {
    using WsConnection = std::remove_pointer_t<decltype(conn)>;
    (void)sizeof(WsConnection);
    if (conn == nullptr) return;
    auto reject = [conn](uvcpp::ws_close_code code, const std::string& reason) {
      conn->close(code, reason);
    };
    auto principal = auth_.current(ws.request());
    if (!principal || !user_can(principal->user, "debug") ||
        !store_.module_enabled("tcpudp") || !transport_ ||
        !transport_->available()) {
      reject(uvcpp::ws_close_code::POLICY_VIOLATION, "traffic stream is unavailable");
      return;
    }
    // WebSocket is not covered by the same-origin policy; reject cross-site
    // upgrades explicitly (same rule as the terminal stream).
    const std::string origin = ws.header("origin");
    if (!origin.empty()) {
      const std::size_t scheme = origin.find("://");
      const std::string authority =
          scheme == std::string::npos ? origin : origin.substr(scheme + 3);
      if (authority != ws.header("host")) {
        reject(uvcpp::ws_close_code::POLICY_VIOLATION, "origin mismatch");
        return;
      }
    }
    const std::string* id_ptr = ws.param("id");
    if (id_ptr == nullptr || id_ptr->empty() ||
        !transport_->listener(*id_ptr).value("ok", false)) {
      reject(uvcpp::ws_close_code::POLICY_VIOLATION, "listener not found");
      return;
    }
    const std::string listener_id = *id_ptr;
    std::uint64_t requested_after = 0;
    if (const std::string* value = ws.query("after")) {
      if (!value->empty() &&
          value->find_first_not_of("0123456789") == std::string::npos) {
        try {
          requested_after = std::stoull(*value);
        } catch (...) {
          requested_after = 0;
        }
      }
    }
    auto send_json_ws = [conn](const nlohmann::json& message) {
      const std::string payload = message.dump();
      conn->send_text(payload.data(), payload.size());
    };
    const int kPageLimit = 500;
    auto first_page = transport_->listener_traffic(listener_id, requested_after, kPageLimit);
    if (!first_page.value("ok", false)) {
      reject(uvcpp::ws_close_code::POLICY_VIOLATION, "listener not found");
      return;
    }
    std::uint64_t first_seq = first_page.value("firstSeq", std::uint64_t{0});
    std::uint64_t snapshot_last = first_page.value("nextSeq", std::uint64_t{0});
    std::uint64_t effective_after = requested_after;
    bool reset_stream = false;
    // A clear resets seq to 1; if the client reconnects with a cursor past
    // the current ring, resend from the start instead of dropping everything.
    if (requested_after > snapshot_last) {
      reset_stream = true;
      effective_after = 0;
      first_page = transport_->listener_traffic(listener_id, 0, kPageLimit);
      if (!first_page.value("ok", false)) {
        reject(uvcpp::ws_close_code::POLICY_VIOLATION, "listener not found");
        return;
      }
      first_seq = first_page.value("firstSeq", std::uint64_t{0});
      snapshot_last = first_page.value("nextSeq", std::uint64_t{0});
    }
    send_json_ws({{"type", "hello"},
                  {"listenerId", listener_id},
                  {"firstSeq", first_seq},
                  {"nextSeq", snapshot_last}});
    if (reset_stream) send_json_ws({{"type", "cleared"}});
    std::uint64_t last_sent_seq = effective_after;
    std::uint64_t cursor = effective_after;
    auto page = first_page;
    for (int pages = 0; pages < 32; ++pages) {
      const auto events = page.value("events", nlohmann::json::array());
      if (!events.is_array()) break;
      for (const auto& event : events) {
        if (!event.is_object()) continue;
        const std::uint64_t seq = event.value("seq", std::uint64_t{0});
        if (seq <= last_sent_seq) continue;
        send_json_ws({{"type", "traffic"}, {"event", event}});
        last_sent_seq = seq;
      }
      if (events.size() < static_cast<std::size_t>(kPageLimit)) break;
      const std::uint64_t next_cursor =
          events.back().value("seq", std::uint64_t{0});
      if (next_cursor <= cursor || next_cursor >= snapshot_last) break;
      cursor = next_cursor;
      page = transport_->listener_traffic(listener_id, cursor, kPageLimit);
      if (!page.value("ok", false)) break;
    }
    auto hub = traffic_hub_;
    if (!hub) {
      reject(uvcpp::ws_close_code::INTERNAL_ERROR, "traffic hub is unavailable");
      return;
    }
    const void* conn_key = static_cast<const void*>(conn);
    hub->subscribe(
        listener_id, conn_key, last_sent_seq,
        [conn](const std::string& payload) {
          conn->send_text(payload.data(), payload.size());
        },
        [conn](const std::string& reason) {
          conn->close(uvcpp::ws_close_code::NORMAL, reason);
        });
    conn->on_text([conn](const std::string& text) {
      auto message = nlohmann::json::parse(text, nullptr, false);
      if (!message.is_object()) return;
      if (message.value("type", std::string()) == "ping") {
        static const std::string pong = R"({"type":"pong"})";
        conn->send_text(pong.data(), pong.size());
      }
    });
    conn->on_close([this, conn_key](uvcpp::ws_close_code, const std::string&) {
      if (traffic_hub_) traffic_hub_->unsubscribe(conn_key);
    });
    conn->on_error([this, conn_key](int, const std::string&) {
      if (traffic_hub_) traffic_hub_->unsubscribe(conn_key);
    });
  };

  app_.websocket("/api/transport/listeners/:id/traffic/ws",
                 [attach_traffic_ws](uvcpp::uvcpp_web_ws_request& ws) {
                   attach_traffic_ws(ws, ws.connection());
                 });
  app_.websocket_connect(
      "/api/transport/listeners/:id/traffic/ws",
      [attach_traffic_ws](uvcpp::uvcpp_web_ws_request& ws,
                          uvcpp::uvcpp_web_ws_session& session) {
        attach_traffic_ws(ws, &session);
      });

  app_.get("/api/transport/listeners/:id/captures",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
             if (!principal) return;
             if (!transport_ || !transport_->available()) {
               send_error(resp, 503, "transport listeners are unavailable", "unavailable");
               return;
             }
             const std::string* id = req.param("id");
             if (!id) {
               send_error(resp, 404, "listener not found", "not_found");
               return;
             }
             std::string category;
             if (const std::string* value = req.query("category")) {
               category = lower(trim(*value));
             }
             if (!category.empty() && category != "https" && category != "mysql-tls" &&
                 category != "plain-http" && category != "plain-mysql") {
               send_error(resp, 400, "unknown capture category", "bad_request");
               return;
             }
             std::string q;
             if (const std::string* value = req.query("q")) q = *value;
             int limit = 100;
             if (const std::string* value = req.query("limit")) {
               limit = std::atoi(value->c_str());
             }
             int offset = 0;
             if (const std::string* value = req.query("offset")) {
               offset = std::atoi(value->c_str());
             }
             const auto result =
                 transport_->listener_captures(*id, category, q, limit, offset);
             if (!result.value("ok", false)) {
               send_error(resp, 404,
                          result.value("error", std::string("listener not found")),
                          "not_found");
               return;
             }
             send_json(resp, 200, result);
           });

  app_.del("/api/transport/listeners/:id/captures",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
             if (!principal) return;
             if (!transport_ || !transport_->available()) {
               send_error(resp, 503, "transport listeners are unavailable", "unavailable");
               return;
             }
             const std::string* id = req.param("id");
             std::string error;
             if (!id || !transport_->listener_clear_captures(*id, &error)) {
               const bool not_found = error == "listener not found";
               send_error(resp, not_found ? 404 : 400,
                          error.empty() ? "listener not found" : error,
                          not_found ? "not_found" : "captures_failed");
               return;
             }
             send_json(resp, 200, {{"ok", true}});
           });

  app_.get("/api/transport/listeners/:id/captures/:cid/export",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
             if (!principal) return;
             if (!transport_ || !transport_->available()) {
               send_error(resp, 503, "transport listeners are unavailable", "unavailable");
               return;
             }
             const std::string* id = req.param("id");
             const std::string* cid = req.param("cid");
             if (!id || !cid) {
               send_error(resp, 404, "capture not found", "not_found");
               return;
             }
             std::string format = "json";
             if (const std::string* value = req.query("format")) {
               format = lower(trim(*value));
               if (format.empty()) format = "json";
             }
             if (format != "json" && format != "text") {
               send_error(resp, 400, "unsupported capture export format", "bad_request");
               return;
             }
             const auto result =
                 transport_->listener_capture_export(*id, *cid, format);
             if (!result.value("ok", false)) {
               const std::string error =
                   result.value("error", std::string("capture not found"));
               const std::string code = result.value("code", std::string());
               const bool not_found =
                   code == "not_found" || error == "listener not found" ||
                   error == "capture not found";
               send_error(resp, not_found ? 404 : 400, error,
                          not_found ? "not_found" : "export_failed");
               return;
             }
             const std::string filename =
                 result.value("filename", std::string("uvscope-capture.json"));
             resp.status(200)
                 .set_header("cache-control", "no-store")
                 .set_header("content-type",
                             result.value("contentType",
                                          std::string("application/json; charset=utf-8")))
                 .set_header("content-disposition",
                             "attachment; filename=\"" + filename + "\"")
                 .body(result.value("body", std::string()));
             resp.end();
           });

  app_.get("/api/transport/listeners/:id/captures/:cid",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
             if (!principal) return;
             if (!transport_ || !transport_->available()) {
               send_error(resp, 503, "transport listeners are unavailable", "unavailable");
               return;
             }
             const std::string* id = req.param("id");
             const std::string* cid = req.param("cid");
             if (!id || !cid) {
               send_error(resp, 404, "capture not found", "not_found");
               return;
             }
             const auto result = transport_->listener_capture(*id, *cid);
             if (!result.value("ok", false)) {
               const std::string error =
                   result.value("error", std::string("capture not found"));
               const bool not_found =
                   result.value("code", std::string()) == "not_found" ||
                   error == "listener not found" || error == "capture not found";
               send_error(resp, not_found ? 404 : 400, error,
                          not_found ? "not_found" : "capture_failed");
               return;
             }
             send_json(resp, 200, result);
           });

  app_.post("/api/tls/inspect", [this](uvcpp::uvcpp_web_request& req,
                                       uvcpp::uvcpp_web_response& resp,
                                       uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tls", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    std::string pem = string_field(*body, "pem");
    if (string_field(*body, "encoding", "text") == "base64") {
      const auto decoded = base64_decode(pem);
      if (!decoded) {
        send_error(resp, 400, "certificate is not valid base64", "invalid_certificate");
        return;
      }
      pem = *decoded;
    }
    std::string error;
    nlohmann::json info = inspect_certificate(pem, &error);
    if (!info.is_object()) {
      send_error(resp, 400, error.empty() ? "certificate parse failed" : error, "invalid_certificate");
      return;
    }
    metrics_.tls_inspections.fetch_add(1);
    add_history(*principal, "tls", "Certificate " + info.value("subject", std::string()), info);
    info["ok"] = true;
    send_json(resp, 200, info);
  });

  app_.post("/api/tls/probe", [this](uvcpp::uvcpp_web_request& req,
                                     uvcpp::uvcpp_web_response& resp,
                                     uvcpp::uvcpp_web_next next) {
    const auto principal = auth_.require_module(req, resp, "tls", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    TlsProbeInput input;
    input.url = string_field(*body, "url");
    input.timeout_ms = int_field(*body, "timeoutMs", 10000);
    input.insecure = bool_field(*body, "insecure", false);
    if (input.url.empty()) {
      send_error(resp, 400, "url is required", "bad_request");
      return;
    }
    post_job(
        [input] { return JobResult{200, run_tls_probe(input)}; }, &resp, next,
        [this, principal](JobResult& result) {
          metrics_.tls_inspections.fetch_add(1);
          const std::string summary =
              "Live " + result.body.value("host", std::string()) + ":" +
              std::to_string(result.body.value("port", 0));
          add_history(*principal, "tls", summary, result.body);
        });
  });

  // Full-render preview: the SPA posts the captured HTML and receives a
  // short-lived token. /preview/:id is served with its own CSP sandbox so the
  // document runs scripts but stays on an opaque origin without uvscope
  // cookies. It is a deliberate, per-preview opt-in.
  app_.post("/api/preview", [this](uvcpp::uvcpp_web_request& req,
                                   uvcpp::uvcpp_web_response& resp,
                                   uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "http", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string html = string_field(*body, "html");
    const std::string base_url = string_field(*body, "baseUrl");
    const std::string mode = lower(string_field(*body, "mode", "safe"));
    if (mode != "safe" && mode != "scripts") {
      send_error(resp, 400, "mode must be safe or scripts", "bad_request");
      return;
    }
    if (html.empty()) {
      send_error(resp, 400, "html is required", "bad_request");
      return;
    }
    if (html.size() > PreviewStore::kMaxDocumentBytes) {
      send_error(resp, 413, "preview document exceeds 8 MiB", "too_large");
      return;
    }
    if (!base_url.empty() && !safe_preview_base(base_url)) {
      send_error(resp, 400, "baseUrl must be an http(s) URL", "bad_request");
      return;
    }
    const auto id = previews_.put(html, base_url, mode);
    if (!id) {
      send_error(resp, 413, "preview document exceeds 8 MiB", "too_large");
      return;
    }
    send_json(resp, 200, {{"ok", true},
                          {"id", *id},
                          {"url", "/preview/" + *id},
                          {"expiresInSeconds", PreviewStore::kTtlSeconds}});
  });

  app_.del("/api/preview/:id", [this](uvcpp::uvcpp_web_request& req,
                                      uvcpp::uvcpp_web_response& resp,
                                      uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "http", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (id) previews_.remove(*id);
    send_json(resp, 200, {{"ok", true}});
  });

  app_.get("/preview/:id", [this](uvcpp::uvcpp_web_request& req,
                                  uvcpp::uvcpp_web_response& resp,
                                  uvcpp::uvcpp_web_next) {
    // Remote-resource variants (CSS, fonts, frames) live on /preview instead
    // of srcdoc because a srcdoc document inherits the SPA's stricter CSP.
    static const char* kSafeCsp =
        "sandbox; default-src 'none'; script-src 'none'; connect-src 'none'; "
        "style-src 'unsafe-inline' http: https:; "
        "img-src http: https: data: blob:; media-src http: https: data: blob:; "
        "font-src http: https: data:; "
        "frame-src http: https: data: blob:; "
        "object-src 'none'; base-uri http: https:; form-action 'none'; "
        "frame-ancestors 'self'";
    static const char* kScriptsCsp =
        "sandbox allow-scripts; default-src 'none'; "
        "script-src 'unsafe-inline' 'unsafe-eval' http: https: data: blob:; "
        "style-src 'unsafe-inline' http: https:; "
        "img-src http: https: data: blob:; media-src http: https: data: blob:; "
        "font-src http: https: data:; connect-src http: https: ws: wss:; "
        "frame-src http: https: data: blob:; worker-src blob: http: https:; "
        "object-src 'none'; base-uri http: https:; form-action 'none'; "
        "frame-ancestors 'self'";
    const std::string* id = req.param("id");
    const auto document = id ? previews_.get(*id) : std::nullopt;
    const char* csp = document && document->mode == "scripts" ? kScriptsCsp : kSafeCsp;
    resp.set_header("content-security-policy", csp)
        .set_header("x-frame-options", "SAMEORIGIN")
        .set_header("cache-control", "no-store")
        .set_header("referrer-policy", "no-referrer");
    if (!document) {
      resp.status(404).body("preview not found or expired", "text/plain; charset=utf-8");
      resp.end();
      return;
    }
    resp.status(200).body(preview_document(document->html, document->base_url),
                          "text/html; charset=utf-8");
    resp.end();
  });
}

// ---------------------------------------------------------------------------
// SOCKS5 servers
// ---------------------------------------------------------------------------
void Application::register_socks5_routes() {
  app_.get("/api/socks5/servers", [this](uvcpp::uvcpp_web_request& req,
                                         uvcpp::uvcpp_web_response& resp,
                                         uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    if (!socks5_) {
      send_error(resp, 503, "SOCKS5 runtime is unavailable", "unavailable");
      return;
    }
    send_json(resp, 200, socks5_->servers());
  });

  app_.post("/api/socks5/servers", [this](uvcpp::uvcpp_web_request& req,
                                          uvcpp::uvcpp_web_response& resp,
                                          uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    if (!socks5_) {
      send_error(resp, 503, "SOCKS5 runtime is unavailable", "unavailable");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    Socks5ServerConfig config;
    config.id = make_id();
    config.name = string_field(*body, "name");
    config.host = string_field(*body, "host", "127.0.0.1");
    config.port = int_field(*body, "port", 0);
    config.auto_start = bool_field(*body, "autoStart", false);
    config.username = string_field(*body, "username");
    config.isolated = bool_field(*body, "isolated", false);
    const std::string password = string_field(*body, "password");
    config.auth_required = !config.username.empty() || !password.empty();
    if (config.host.empty() || config.port <= 0 || config.port > 65535) {
      send_error(resp, 400, "host and port are required", "bad_request");
      return;
    }
    if (config.auth_required && (config.username.empty() || password.empty())) {
      send_error(resp, 400, "username and password are both required", "bad_request");
      return;
    }
    if (config.auth_required) config.password_hash = password_hash(password);
    config.created_at = now_iso8601();

    std::string error;
    if (!socks5_->add_server(config, &error)) {
      send_error(resp, 400, error, "socks5_server_failed");
      return;
    }
    if (!store_.save_socks5_server(config, &error)) {
      socks5_->remove_server(config.id, nullptr);
      send_error(resp, 500, error, "persist_failed");
      return;
    }
    const bool started = bool_field(*body, "start", true);
    if (started) {
      if (!socks5_->start_server(config.id, &error)) {
        socks5_->remove_server(config.id, nullptr);
        store_.delete_socks5_server(config.id, nullptr);
        send_error(resp, 400, error, "socks5_server_failed");
        return;
      }
    }
    supervise_socks5(config, started);
    send_json(resp, 200, {{"ok", true}, {"server", config.id}});
  });

  app_.get("/api/socks5/servers/:id", [this](uvcpp::uvcpp_web_request& req,
                                             uvcpp::uvcpp_web_response& resp,
                                             uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !socks5_) {
      send_error(resp, 404, "SOCKS5 server not found", "not_found");
      return;
    }
    const auto result = socks5_->server(*id);
    if (!result.value("ok", false)) {
      send_error(resp, 404, result.value("error", std::string("SOCKS5 server not found")),
                 "not_found");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.post("/api/socks5/servers/:id/start", [this](uvcpp::uvcpp_web_request& req,
                                                    uvcpp::uvcpp_web_response& resp,
                                                    uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    std::string error;
    if (!id || !socks5_ || !socks5_->start_server(*id, &error)) {
      send_error(resp, 400, error.empty() ? "SOCKS5 server not found" : error,
                 "socks5_server_failed");
      return;
    }
    if (supervisor_) supervisor_->set_desired(*id, true);
    send_json(resp, 200, {{"ok", true}});
  });

  app_.post("/api/socks5/servers/:id/stop", [this](uvcpp::uvcpp_web_request& req,
                                                   uvcpp::uvcpp_web_response& resp,
                                                   uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    std::string error;
    if (!id || !socks5_ || !socks5_->stop_server(*id, &error)) {
      send_error(resp, 400, error.empty() ? "SOCKS5 server not found" : error,
                 "socks5_server_failed");
      return;
    }
    if (supervisor_) supervisor_->set_desired(*id, false);
    send_json(resp, 200, {{"ok", true}});
  });

  app_.del("/api/socks5/servers/:id", [this](uvcpp::uvcpp_web_request& req,
                                             uvcpp::uvcpp_web_response& resp,
                                             uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    // Unregister first so the watchdog cannot restart a deleted server.
    if (id && supervisor_) supervisor_->unregister_service(*id);
    if (!id || !socks5_ || !socks5_->remove_server(*id, nullptr)) {
      send_error(resp, 404, "SOCKS5 server not found", "not_found");
      return;
    }
    store_.delete_socks5_server(*id, nullptr);
    send_json(resp, 200, {{"ok", true}});
  });

  app_.get("/api/socks5/servers/:id/events", [this](uvcpp::uvcpp_web_request& req,
                                                    uvcpp::uvcpp_web_response& resp,
                                                    uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !socks5_) {
      send_error(resp, 404, "SOCKS5 server not found", "not_found");
      return;
    }
    std::uint64_t after = 0;
    if (const std::string* value = req.query("after")) {
      after = std::strtoull(value->c_str(), nullptr, 10);
    }
    int limit = 200;
    if (const std::string* value = req.query("limit")) limit = std::atoi(value->c_str());
    const auto result = socks5_->server_events(*id, after, limit);
    if (!result.value("ok", false)) {
      send_error(resp, 404, result.value("error", std::string("SOCKS5 server not found")),
                 "not_found");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.get("/api/socks5/servers/:id/sessions", [this](uvcpp::uvcpp_web_request& req,
                                                      uvcpp::uvcpp_web_response& resp,
                                                      uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !socks5_) {
      send_error(resp, 404, "SOCKS5 server not found", "not_found");
      return;
    }
    const auto result = socks5_->server_sessions(*id);
    if (!result.value("ok", false)) {
      send_error(resp, 404, result.value("error", std::string("SOCKS5 server not found")),
                 "not_found");
      return;
    }
    send_json(resp, 200, result);
  });
}

// ---------------------------------------------------------------------------
// Address groups and routing rules
//
// The built-in groups are shared by the SOCKS5 and HTTP proxy clients; custom
// groups are stored as CIDR text so the settings page can round-trip them.
// ---------------------------------------------------------------------------
namespace {

std::vector<AddressGroup> all_address_groups(const Store& store) {
  std::vector<AddressGroup> groups = builtin_address_groups();
  for (auto& group : store.address_groups()) groups.push_back(std::move(group));
  return groups;
}

bool group_name_taken(const std::vector<AddressGroup>& groups,
                      const std::string& name, const std::string& except_id) {
  const std::string wanted = lower(name);
  for (const auto& group : groups) {
    if (group.id == except_id) continue;
    if (lower(group.name) == wanted) return true;
  }
  return false;
}

}  // namespace

void Application::register_routing_routes() {
  app_.get("/api/routing", [this](uvcpp::uvcpp_web_request& req,
                                  uvcpp::uvcpp_web_response& resp,
                                  uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    const auto groups = all_address_groups(store_);
    nlohmann::json list = nlohmann::json::array();
    std::size_t ipv4_ranges = 0;
    std::size_t ipv6_ranges = 0;
    for (const auto& group : groups) {
      list.push_back(address_group_json(group));
      if (group.id != "mainland") continue;
      for (const auto& range : group.ranges) {
        if (range.v6) {
          ++ipv6_ranges;
        } else {
          ++ipv4_ranges;
        }
      }
    }
    const auto config = store_.routing_config();
    send_json(resp, 200,
              {{"ok", true},
               {"groups", list},
               {"routing", routing_config_json(config)},
               {"geo",
                {{"source", kGeoMainlandSource},
                 {"ipv4Ranges", ipv4_ranges},
                 {"ipv6Ranges", ipv6_ranges}}}});
  });

  app_.post("/api/routing/groups", [this](uvcpp::uvcpp_web_request& req,
                                          uvcpp::uvcpp_web_response& resp,
                                          uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    AddressGroup group;
    std::string error;
    if (!custom_group_from_json(*body, &group, &error)) {
      send_error(resp, 400, error, "bad_request");
      return;
    }
    auto groups = store_.address_groups();
    if (group_name_taken(builtin_address_groups(), group.name, std::string()) ||
        group_name_taken(groups, group.name, std::string())) {
      send_error(resp, 400, "an address group with that name already exists",
                 "duplicate_group");
      return;
    }
    group.id = make_id();
    groups.push_back(group);
    if (!store_.save_address_groups(groups, &error)) {
      send_error(resp, 500, error, "persist_failed");
      return;
    }
    reload_routing();
    audit_event(store_, req, principal->user, "routing.group.create",
                group.id, group.name);
    send_json(resp, 200, {{"ok", true}, {"group", address_group_json(group)}});
  });

  app_.put("/api/routing/groups/:id", [this](uvcpp::uvcpp_web_request& req,
                                             uvcpp::uvcpp_web_response& resp,
                                             uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id) {
      send_error(resp, 400, "group id is required", "bad_request");
      return;
    }
    for (const auto& group : builtin_address_groups()) {
      if (group.id == *id) {
        send_error(resp, 400, "built-in address groups cannot be modified",
                   "builtin_group");
        return;
      }
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    AddressGroup updated;
    std::string error;
    if (!custom_group_from_json(*body, &updated, &error)) {
      send_error(resp, 400, error, "bad_request");
      return;
    }
    auto groups = store_.address_groups();
    auto it = std::find_if(groups.begin(), groups.end(),
                           [&](const AddressGroup& group) { return group.id == *id; });
    if (it == groups.end()) {
      send_error(resp, 404, "address group not found", "not_found");
      return;
    }
    if (group_name_taken(builtin_address_groups(), updated.name, *id) ||
        group_name_taken(groups, updated.name, *id)) {
      send_error(resp, 400, "an address group with that name already exists",
                 "duplicate_group");
      return;
    }
    updated.id = *id;
    *it = std::move(updated);
    if (!store_.save_address_groups(groups, &error)) {
      send_error(resp, 500, error, "persist_failed");
      return;
    }
    reload_routing();
    audit_event(store_, req, principal->user, "routing.group.update", *id, "");
    send_json(resp, 200, {{"ok", true}, {"group", address_group_json(*it)}});
  });

  app_.del("/api/routing/groups/:id", [this](uvcpp::uvcpp_web_request& req,
                                             uvcpp::uvcpp_web_response& resp,
                                             uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id) {
      send_error(resp, 400, "group id is required", "bad_request");
      return;
    }
    for (const auto& group : builtin_address_groups()) {
      if (group.id == *id) {
        send_error(resp, 400, "built-in address groups cannot be modified",
                   "builtin_group");
        return;
      }
    }
    auto groups = store_.address_groups();
    const auto before = groups.size();
    groups.erase(std::remove_if(groups.begin(), groups.end(),
                                [&](const AddressGroup& group) {
                                  return group.id == *id;
                                }),
                 groups.end());
    if (groups.size() == before) {
      send_error(resp, 404, "address group not found", "not_found");
      return;
    }
    for (const auto& rule : store_.routing_config().rules) {
      if (rule.groupId != *id) continue;
      send_error(resp, 400, "the address group is used by a routing rule",
                 "group_in_use");
      return;
    }
    std::string error;
    if (!store_.save_address_groups(groups, &error)) {
      send_error(resp, 500, error, "persist_failed");
      return;
    }
    reload_routing();
    audit_event(store_, req, principal->user, "routing.group.delete", *id, "");
    send_json(resp, 200, {{"ok", true}});
  });

  app_.put("/api/routing/rules", [this](uvcpp::uvcpp_web_request& req,
                                        uvcpp::uvcpp_web_response& resp,
                                        uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    nlohmann::json payload = *body;
    std::string error;
    // A supplied `password` is encrypted before it reaches the rule parser;
    // any client-supplied `passwordEnc` is discarded so a caller cannot plant
    // an arbitrary blob. Without a new password the stored blob of the same
    // rule id is kept, so editing a rule does not silently clear it.
    const RoutingConfig current = store_.routing_config();
    std::map<std::string, std::string> existing_passwords;
    for (const auto& rule : current.rules) {
      existing_passwords[rule.id] = rule.proxy.passwordEnc;
    }
    const std::string default_password = current.defaultProxy.passwordEnc;
    auto normalize_proxy = [this, &error](nlohmann::json& container,
                                          const std::string& fallback) -> bool {
      if (!container.is_object()) return true;
      auto proxy = container.find("proxy");
      if (proxy == container.end() || !proxy->is_object()) return true;
      proxy->erase("passwordEnc");
      auto clear = proxy->find("clearPassword");
      if (clear != proxy->end()) {
        const bool should_clear = clear->is_boolean() && clear->get<bool>();
        proxy->erase(clear);
        if (should_clear) {
          proxy->erase("password");
          return true;
        }
      }
      auto password = proxy->find("password");
      if (password == proxy->end()) {
        if (!fallback.empty()) (*proxy)["passwordEnc"] = fallback;
        return true;
      }
      if (!password->is_string()) {
        error = "proxy password must be a string";
        return false;
      }
      std::string encoded;
      if (!secrets_ ||
          !secrets_->encrypt(password->get<std::string>(), &encoded, &error)) {
        return false;
      }
      (*proxy)["passwordEnc"] = std::move(encoded);
      proxy->erase("password");
      return true;
    };
    bool passwords_ok = true;
    auto rules_it = payload.find("rules");
    if (rules_it != payload.end() && rules_it->is_array()) {
      for (auto& rule : *rules_it) {
        const std::string id = rule.is_object() ? rule.value("id", std::string()) : std::string();
        const auto known = existing_passwords.find(id);
        const std::string fallback =
            known == existing_passwords.end() ? std::string() : known->second;
        if (!normalize_proxy(rule, fallback)) {
          passwords_ok = false;
          break;
        }
      }
    }
    if (passwords_ok) {
      auto default_it = payload.find("default");
      if (default_it != payload.end() &&
          !normalize_proxy(*default_it, default_password)) {
        passwords_ok = false;
      }
    }
    if (!passwords_ok) {
      send_error(resp, 500,
                 error.empty() ? "cannot encrypt the proxy password" : error,
                 "secret_store_failed");
      return;
    }
    const auto groups = all_address_groups(store_);
    RoutingConfig config;
    if (!routing_config_from_json(payload, groups, &config, &error)) {
      send_error(resp, 400, error, "bad_request");
      return;
    }
    if (!store_.save_routing_config(config, &error)) {
      send_error(resp, 500, error, "persist_failed");
      return;
    }
    reload_routing();
    audit_event(store_, req, principal->user, "routing.rules.update", "",
                std::to_string(config.rules.size()) + " rules");
    send_json(resp, 200, {{"ok", true}, {"routing", routing_config_json(config)}});
  });

  app_.post("/api/routing/match", [this](uvcpp::uvcpp_web_request& req,
                                         uvcpp::uvcpp_web_response& resp,
                                         uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string address = string_field(*body, "address");
    IpAddress ip;
    std::string error;
    if (!parse_ip_address(address, &ip, &error)) {
      send_error(resp, 400, error, "bad_request");
      return;
    }
    const auto groups = all_address_groups(store_);
    const auto config = store_.routing_config();
    const auto decision = route_decide(config, groups, ip);
    send_json(resp, 200,
              {{"ok", true},
               {"address", address},
               {"groups", matching_group_ids(groups, ip)},
               {"matched", decision.matched},
               {"groupId", decision.groupId},
               {"ruleId", decision.ruleId},
               {"action", decision.action},
               {"proxy", routing_proxy_json(decision.proxy)},
               {"reason", decision.reason}});
  });
}

// ---------------------------------------------------------------------------
// Virtual terminals
// ---------------------------------------------------------------------------
void Application::register_terminal_routes() {
  auto can_access = [this](const Principal& principal, const std::string& id) {
    if (principal.user.role == "admin") return terminal_ && terminal_->session(id).value("ok", false);
    std::int64_t owner = 0;
    return terminal_ && terminal_->owner_of(id, &owner) && owner == principal.user.id;
  };

  app_.get("/api/terminal/sessions", [this](uvcpp::uvcpp_web_request& req,
                                            uvcpp::uvcpp_web_response& resp,
                                            uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "terminal", "terminal.use");
    if (!principal) return;
    if (!terminal_ || !terminal_->available()) {
      send_error(resp, 503, terminal_ ? terminal_->start_error() : "terminal is unavailable",
                 "unavailable");
      return;
    }
    const bool all = principal->user.role == "admin" && req.query("all") != nullptr;
    send_json(resp, 200, terminal_->sessions(principal->user.id, all));
  });

  app_.post("/api/terminal/sessions", [this](uvcpp::uvcpp_web_request& req,
                                             uvcpp::uvcpp_web_response& resp,
                                             uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "terminal", "terminal.use");
    if (!principal) return;
    if (!terminal_ || !terminal_->available()) {
      send_error(resp, 503, terminal_ ? terminal_->start_error() : "terminal is unavailable",
                 "unavailable");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    TerminalConfig config;
    config.name = string_field(*body, "name");
    config.shell = string_field(*body, "shell");
    config.cwd = string_field(*body, "cwd");
    config.cols = int_field(*body, "cols", 100);
    config.rows = int_field(*body, "rows", 30);
    config.isolated = bool_field(*body, "isolated", false);
    std::string error;
    auto result = terminal_->create(principal->user.id, principal->user.username, config, &error);
    if (!result.is_object() || !result.value("ok", false)) {
      send_error(resp, 400, error.empty() ? "could not create terminal" : error,
                 "terminal_failed");
      return;
    }
    const auto session = result.value("session", nlohmann::json::object());
    if (session.value("isolated", false)) {
      supervise_terminal(session.value("id", std::string()),
                         session.value("name", std::string()));
    }
    send_json(resp, 200, result);
  });

  app_.get("/api/terminal/sessions/:id", [this, can_access](uvcpp::uvcpp_web_request& req,
                                                            uvcpp::uvcpp_web_response& resp,
                                                            uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "terminal", "terminal.use");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !terminal_ || !can_access(*principal, *id)) {
      send_error(resp, 404, "terminal not found", "not_found");
      return;
    }
    send_json(resp, 200, terminal_->session(*id));
  });

  app_.del("/api/terminal/sessions/:id", [this, can_access](uvcpp::uvcpp_web_request& req,
                                                            uvcpp::uvcpp_web_response& resp,
                                                            uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "terminal", "terminal.use");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !terminal_ || !can_access(*principal, *id)) {
      send_error(resp, 404, "terminal not found", "not_found");
      return;
    }
    // Unregister first: a supervised isolated terminal would otherwise be
    // restarted by the watchdog between close and unregister.
    if (supervisor_) supervisor_->unregister_service(*id);
    std::string error;
    if (!terminal_->close(*id, &error)) {
      send_error(resp, 400, error, "terminal_failed");
      return;
    }
    send_json(resp, 200, {{"ok", true}});
  });

  app_.post("/api/terminal/sessions/:id/input",
            [this, can_access](uvcpp::uvcpp_web_request& req,
                               uvcpp::uvcpp_web_response& resp,
                               uvcpp::uvcpp_web_next) {
              const auto principal = auth_.require_module(req, resp, "terminal", "terminal.use");
              if (!principal) return;
              const std::string* id = req.param("id");
              if (!id || !terminal_ || !can_access(*principal, *id)) {
                send_error(resp, 404, "terminal not found", "not_found");
                return;
              }
              const auto body = parse_json(req, resp);
              if (!body) return;
              std::string data = string_field(*body, "data");
              const std::string encoding = lower(string_field(*body, "encoding", "text"));
              if (encoding == "hex") {
                const auto decoded = hex_decode(data);
                if (!decoded) {
                  send_error(resp, 400, "data is not valid hex", "bad_request");
                  return;
                }
                data = *decoded;
              } else if (encoding == "base64") {
                const auto decoded = base64_decode(data);
                if (!decoded) {
                  send_error(resp, 400, "data is not valid base64", "bad_request");
                  return;
                }
                data = *decoded;
              }
              std::string error;
              if (!terminal_->input(*id, data, &error)) {
                send_error(resp, 400, error, "terminal_failed");
                return;
              }
              send_json(resp, 200, {{"ok", true}});
            });

  app_.post("/api/terminal/sessions/:id/resize",
            [this, can_access](uvcpp::uvcpp_web_request& req,
                               uvcpp::uvcpp_web_response& resp,
                               uvcpp::uvcpp_web_next) {
              const auto principal = auth_.require_module(req, resp, "terminal", "terminal.use");
              if (!principal) return;
              const std::string* id = req.param("id");
              if (!id || !terminal_ || !can_access(*principal, *id)) {
                send_error(resp, 404, "terminal not found", "not_found");
                return;
              }
              const auto body = parse_json(req, resp);
              if (!body) return;
              std::string error;
              if (!terminal_->resize(*id, int_field(*body, "cols", 100),
                                     int_field(*body, "rows", 30), &error)) {
                send_error(resp, 400, error, "terminal_failed");
                return;
              }
              send_json(resp, 200, {{"ok", true}});
            });

  app_.get("/api/terminal/sessions/:id/output",
           [this, can_access](uvcpp::uvcpp_web_request& req,
                              uvcpp::uvcpp_web_response& resp,
                              uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "terminal", "terminal.use");
             if (!principal) return;
             const std::string* id = req.param("id");
             if (!id || !terminal_ || !can_access(*principal, *id)) {
               send_error(resp, 404, "terminal not found", "not_found");
               return;
             }
             std::uint64_t after = 0;
             if (const std::string* value = req.query("after")) {
               after = std::strtoull(value->c_str(), nullptr, 10);
             }
             int limit = 200;
             if (const std::string* value = req.query("limit")) {
               limit = std::atoi(value->c_str());
             }
             send_json(resp, 200, terminal_->output(*id, after, limit));
           });


  app_.get("/api/terminal/commands", [this](uvcpp::uvcpp_web_request& req,
                                             uvcpp::uvcpp_web_response& resp,
                                             uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "terminal", "terminal.use");
    if (!principal) return;
    std::string platform;
    if (const std::string* value = req.query("platform")) platform = lower(*value);
    std::string category;
    if (const std::string* value = req.query("category")) category = *value;
    std::string search;
    if (const std::string* value = req.query("q")) search = *value;
    const bool all = principal->user.role == "admin" && req.query("all") != nullptr;
    nlohmann::json commands = nlohmann::json::array();
    for (const auto& command : store_.terminal_commands(principal->user.id, platform,
                                                        category, search, all)) {
      commands.push_back(terminal_command_json(command));
    }
    send_json(resp, 200, {{"ok", true}, {"commands", commands}});
  });

  app_.post("/api/terminal/commands", [this](uvcpp::uvcpp_web_request& req,
                                              uvcpp::uvcpp_web_response& resp,
                                              uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "terminal", "terminal.use");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    TerminalCommand command;
    command.owner_id = principal->user.id;
    command.category = "custom";
    command.platform = "both";
    apply_terminal_command(*body, &command);
    std::string error;
    if (!validate_terminal_command(command, &error) ||
        !store_.add_terminal_command(command, &error)) {
      send_error(resp, 400, error, "command_failed");
      return;
    }
    send_json(resp, 200, {{"ok", true}, {"command", terminal_command_json(command)}});
  });

  app_.patch("/api/terminal/commands/:id",
             [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                    uvcpp::uvcpp_web_next) {
               const auto principal =
                   auth_.require_module(req, resp, "terminal", "terminal.use");
               if (!principal) return;
               const std::string* id = req.param("id");
               if (!id) {
                 send_error(resp, 400, "command id is required", "bad_request");
                 return;
               }
               auto existing = store_.terminal_command(std::strtoll(id->c_str(), nullptr, 10));
               if (!existing) {
                 send_error(resp, 404, "command not found", "not_found");
                 return;
               }
               const auto body = parse_json(req, resp);
               if (!body) return;
               apply_terminal_command(*body, &*existing);
               std::string error;
               if (!validate_terminal_command(*existing, &error) ||
                   !store_.update_terminal_command(*existing, principal->user.id,
                                                   principal->user.role == "admin", &error)) {
                 send_error(resp, 400, error, "command_failed");
                 return;
               }
               send_json(resp, 200, {{"ok", true},
                                     {"command", terminal_command_json(*existing)}});
             });

  app_.del("/api/terminal/commands/:id",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "terminal", "terminal.use");
             if (!principal) return;
             const std::string* id = req.param("id");
             if (!id) {
               send_error(resp, 400, "command id is required", "bad_request");
               return;
             }
             std::string error;
             if (!store_.delete_terminal_command(std::strtoll(id->c_str(), nullptr, 10),
                                                 principal->user.id,
                                                 principal->user.role == "admin", &error)) {
               send_error(resp, 400, error, "command_failed");
               return;
             }
             send_json(resp, 200, {{"ok", true}});
           });

  app_.post("/api/terminal/commands/restore",
            [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                   uvcpp::uvcpp_web_next) {
              const auto principal =
                  auth_.require_module(req, resp, "terminal", "admin.settings");
              if (!principal) return;
              std::string error;
              if (!store_.restore_terminal_commands(&error)) {
                send_error(resp, 500, error, "command_failed");
                return;
              }
              send_json(resp, 200, {{"ok", true}});
            });

  auto attach_terminal_ws = [this](uvcpp::uvcpp_web_ws_request& ws, auto* conn) {
                   using WsConnection = std::remove_pointer_t<decltype(conn)>;
                   if (conn == nullptr) return;
                   auto principal = auth_.current(ws.request());
                   if (!principal || !user_can(principal->user, "terminal.use") ||
                       !store_.module_enabled("terminal") || !terminal_ ||
                       !terminal_->available()) {
                     conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                                 "terminal is unavailable");
                     return;
                   }
                   const std::string* id = ws.param("id");
                   if (id == nullptr) {
                     conn->close(uvcpp::ws_close_code::PROTOCOL_ERROR,
                                 "terminal id is required");
                     return;
                   }
                   if (principal->user.role != "admin") {
                     std::int64_t owner = 0;
                     if (!terminal_->owner_of(*id, &owner) || owner != principal->user.id) {
                       conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                                   "terminal does not belong to this user");
                       return;
                     }
                   } else if (!terminal_->session(*id).value("ok", false)) {
                     conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                                 "terminal not found");
                     return;
                   }
                   // WebSocket is not covered by the same-origin policy; reject
                   // cross-site upgrades explicitly.
                   const std::string origin = ws.header("origin");
                   if (!origin.empty()) {
                     const std::size_t scheme = origin.find("://");
                     const std::string authority =
                         scheme == std::string::npos ? origin : origin.substr(scheme + 3);
                     if (authority != ws.header("host")) {
                       conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                                   "origin mismatch");
                       return;
                     }
                   }

                   auto* attachment = new TerminalWsAttachment<WsConnection>();
                   attachment->manager = terminal_.get();
                   attachment->id = *id;
                   attachment->conn = conn;
                   auto* timer = new uv_timer_t();
                   timer->data = attachment;
                   attachment->timer = timer;
                   uvcpp::uvcpp_loop* loop = app_.loop();
                   if (loop == nullptr ||
                       uv_timer_init(reinterpret_cast<uv_loop_t*>(loop->get_handle()),
                                     timer) != 0) {
                     delete timer;
                     delete attachment;
                     conn->close(uvcpp::ws_close_code::INTERNAL_ERROR,
                                 "cannot start terminal stream");
                     return;
                   }

                   conn->on_text([attachment](const std::string& text) {
                     if (attachment->conn == nullptr) return;
                     auto message = nlohmann::json::parse(text, nullptr, false);
                     if (!message.is_object()) {
                       std::string error;
                       attachment->manager->input(attachment->id, text, &error);
                       return;
                     }
                     const std::string type = message.value("type", std::string());
                     if (type == "input") {
                       std::string data = message.value("data", std::string());
                       const std::string encoding =
                           lower(message.value("encoding", std::string("text")));
                       if (encoding == "hex") {
                         const auto decoded = hex_decode(data);
                         if (!decoded) return;
                         data = *decoded;
                       } else if (encoding == "base64") {
                         const auto decoded = base64_decode(data);
                         if (!decoded) return;
                         data = *decoded;
                       }
                       std::string error;
                       if (!attachment->manager->input(attachment->id, data, &error)) {
                         nlohmann::json reply = {{"type", "error"}, {"error", error}};
                         const std::string payload = reply.dump();
                         attachment->conn->send_text(payload.data(), payload.size());
                       }
                     } else if (type == "resize") {
                       attachment->manager->resize(
                           attachment->id, message.value("cols", 100),
                           message.value("rows", 30), nullptr);
                     } else if (type == "ping") {
                       static const std::string pong = R"({"type":"pong"})";
                       attachment->conn->send_text(pong.data(), pong.size());
                     }
                   });
                   conn->on_binary([attachment](const std::uint8_t* data, std::size_t len) {
                     if (attachment->conn == nullptr || data == nullptr) return;
                     attachment->manager->input(
                         attachment->id,
                         std::string(reinterpret_cast<const char*>(data), len), nullptr);
                   });
                   auto cleanup = [attachment](uvcpp::ws_close_code, const std::string&) {
                     if (attachment->timer != nullptr) {
                       terminal_ws_cleanup<WsConnection>(attachment->timer);
                     }
                   };
                   conn->on_close(cleanup);
                   conn->on_error([attachment](int, const std::string&) {
                     if (attachment->timer != nullptr) {
                       terminal_ws_cleanup<WsConnection>(attachment->timer);
                     }
                   });
                   uv_timer_start(timer, terminal_ws_tick<WsConnection>, 25, 25);
                   terminal_->redraw(*id, nullptr);
                   const std::string hello = R"({"type":"attached","id":")" + *id + "\"}";
                   conn->send_text(hello.data(), hello.size());
                 };

  app_.websocket("/api/terminal/ws/:id",
                 [attach_terminal_ws](uvcpp::uvcpp_web_ws_request& ws) {
                   attach_terminal_ws(ws, ws.connection());
                 });
  app_.websocket_connect(
      "/api/terminal/ws/:id",
      [attach_terminal_ws](uvcpp::uvcpp_web_ws_request& ws,
                           uvcpp::uvcpp_web_ws_session& session) {
        attach_terminal_ws(ws, &session);
      });
}

// ---------------------------------------------------------------------------
// Backend WebSocket sessions
// ---------------------------------------------------------------------------
void Application::register_file_routes() {
  auto error_status = [](const std::string& code) {
    if (code == "not_found" || code == "not_a_directory" || code == "not_a_file" ||
        code == "upload_not_found") {
      return 404;
    }
    if (code == "outside_roots" || code == "no_roots" || code == "permission_denied" ||
        code == "root_protected") {
      return 403;
    }
    if (code == "exists" || code == "conflict" || code == "upload_offset") return 409;
    if (code == "too_large") return 413;
    if (code == "invalid_path" || code == "invalid_encoding" || code == "bad_request" ||
        code == "parent_missing" || code == "upload_incomplete") {
      return 400;
    }
    return 500;
  };

  app_.get("/api/files/roots", [this](uvcpp::uvcpp_web_request& req,
                                       uvcpp::uvcpp_web_response& resp,
                                       uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.read");
    if (!principal) return;
    auto body = files_->roots(principal->user);
    body["ok"] = true;
    send_json(resp, 200, body);
  });

  app_.get("/api/files/list", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                    uvcpp::uvcpp_web_response& resp,
                                                    uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.read");
    if (!principal) return;
    const std::string* path = req.query("path");
    if (path == nullptr || path->empty()) {
      send_error(resp, 400, "path is required", "invalid_path");
      return;
    }
    nlohmann::json body;
    std::string error;
    std::string code;
    if (!files_->list(principal->user, *path, &body, &error, &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    body["ok"] = true;
    send_json(resp, 200, body);
  });

  app_.get("/api/files/read", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                    uvcpp::uvcpp_web_response& resp,
                                                    uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.read");
    if (!principal) return;
    const std::string* path = req.query("path");
    if (path == nullptr || path->empty()) {
      send_error(resp, 400, "path is required", "invalid_path");
      return;
    }
    std::size_t max_bytes = 2 * 1024 * 1024;
    if (const std::string* max_text = req.query("max")) {
      max_bytes = static_cast<std::size_t>(std::strtoull(max_text->c_str(), nullptr, 10));
    }
    max_bytes = std::min<std::size_t>(std::max<std::size_t>(max_bytes, 1024),
                                      8 * 1024 * 1024);
    nlohmann::json body;
    std::string error;
    std::string code;
    if (!files_->read(principal->user, *path, max_bytes, &body, &error, &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    body["ok"] = true;
    send_json(resp, 200, body);
  });

  app_.get("/api/files/download", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                        uvcpp::uvcpp_web_response& resp,
                                                        uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.read");
    if (!principal) return;
    const std::string* path = req.query("path");
    if (path == nullptr || path->empty()) {
      send_error(resp, 400, "path is required", "invalid_path");
      return;
    }
    std::filesystem::path file;
    std::uint64_t size = 0;
    std::string error;
    std::string code;
    if (!files_->resolve_download(principal->user, *path, &file, &size, &error, &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    resp.set_header("content-type", "application/octet-stream")
        .set_header("content-disposition",
                    FilesManager::content_disposition(file.filename().u8string()))
        .set_header("cache-control", "no-store");
    audit_event(store_, req, principal->user, "files.download", *path,
                "bytes=" + std::to_string(size));
    resp.send_file(file.string(), static_cast<std::int64_t>(size));
  });

  app_.put("/api/files/write", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                     uvcpp::uvcpp_web_response& resp,
                                                     uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.write");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string path = string_field(*body, "path");
    if (path.empty()) {
      send_error(resp, 400, "path is required", "invalid_path");
      return;
    }
    const std::string content = string_field(*body, "content");
    const std::string encoding = lower(string_field(*body, "encoding", "text"));
    const std::string expected_hash = string_field(*body, "expectedHash");
    nlohmann::json result;
    std::string error;
    std::string code;
    if (!files_->write(principal->user, path, content, encoding, expected_hash, &result,
                       &error, &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    audit_event(store_, req, principal->user, "files.write", path,
                "encoding=" + encoding + " bytes=" +
                    std::to_string(result.value("size", std::size_t(0))));
    result["ok"] = true;
    send_json(resp, 200, result);
  });

  app_.post("/api/files/mkdir", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                      uvcpp::uvcpp_web_response& resp,
                                                      uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.write");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string path = string_field(*body, "path");
    if (path.empty()) {
      send_error(resp, 400, "path is required", "invalid_path");
      return;
    }
    nlohmann::json result;
    std::string error;
    std::string code;
    if (!files_->make_directory(principal->user, path, &result, &error, &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    audit_event(store_, req, principal->user, "files.mkdir", path, "");
    result["ok"] = true;
    send_json(resp, 200, result);
  });

  app_.post("/api/files/rename", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                       uvcpp::uvcpp_web_response& resp,
                                                       uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.write");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string from = string_field(*body, "from");
    const std::string to = string_field(*body, "to");
    if (from.empty() || to.empty()) {
      send_error(resp, 400, "from and to are required", "invalid_path");
      return;
    }
    nlohmann::json result;
    std::string error;
    std::string code;
    if (!files_->rename_path(principal->user, from, to, &result, &error, &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    audit_event(store_, req, principal->user, "files.rename", from, "to=" + to);
    result["ok"] = true;
    send_json(resp, 200, result);
  });

  app_.post("/api/files/delete", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                       uvcpp::uvcpp_web_response& resp,
                                                       uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.delete");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string path = string_field(*body, "path");
    if (path.empty()) {
      send_error(resp, 400, "path is required", "invalid_path");
      return;
    }
    const bool permanent = bool_field(*body, "permanent", false);
    if (permanent && !bool_field(*body, "confirm", false)) {
      send_error(resp, 400, "permanent deletion requires confirmation", "bad_request");
      return;
    }
    nlohmann::json result;
    std::string error;
    std::string code;
    if (!files_->remove_path(principal->user, path, permanent, &result, &error, &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    audit_event(store_, req, principal->user,
                permanent ? "files.delete" : "files.trash", path,
                permanent ? "permanent" : "trashId=" + result.value("trashId", ""));
    result["ok"] = true;
    send_json(resp, 200, result);
  });

  app_.get("/api/files/trash", [this](uvcpp::uvcpp_web_request& req,
                                       uvcpp::uvcpp_web_response& resp,
                                       uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.delete");
    if (!principal) return;
    nlohmann::json body;
    std::string error;
    if (!files_->trash_list(principal->user, &body, &error)) {
      send_error(resp, 500, error, "io_error");
      return;
    }
    body["ok"] = true;
    send_json(resp, 200, body);
  });

  app_.post("/api/files/trash/restore", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                              uvcpp::uvcpp_web_response& resp,
                                                              uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.delete");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string id = string_field(*body, "id");
    nlohmann::json result;
    std::string error;
    std::string code;
    if (!files_->trash_restore(principal->user, id, &result, &error, &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    audit_event(store_, req, principal->user, "files.trash_restore", id,
                result.value("path", ""));
    result["ok"] = true;
    send_json(resp, 200, result);
  });

  app_.post("/api/files/trash/purge", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                           uvcpp::uvcpp_web_response& resp,
                                                           uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.delete");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string id = string_field(*body, "id");
    nlohmann::json result;
    std::string error;
    std::string code;
    if (!files_->trash_purge(principal->user, id, &result, &error, &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    audit_event(store_, req, principal->user, "files.trash_purge", id, "");
    result["ok"] = true;
    send_json(resp, 200, result);
  });

  app_.post("/api/files/upload/init", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                           uvcpp::uvcpp_web_response& resp,
                                                           uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.write");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string path = string_field(*body, "path");
    if (path.empty()) {
      send_error(resp, 400, "path is required", "invalid_path");
      return;
    }
    const std::int64_t size = body->value("size", static_cast<std::int64_t>(-1));
    std::string id;
    std::string error;
    std::string code;
    if (!files_->upload_init(principal->user, path, size, &id, &error, &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    send_json(resp, 200, {{"ok", true}, {"uploadId", id}});
  });

  app_.put("/api/files/upload/:id", [this, error_status](uvcpp::uvcpp_web_request& req,
                                                         uvcpp::uvcpp_web_response& resp,
                                                         uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "files.write");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (id == nullptr || id->empty()) {
      send_error(resp, 400, "upload id is required", "bad_request");
      return;
    }
    const std::string offset_text = req.header("x-upload-offset", "0");
    const std::uint64_t offset =
        static_cast<std::uint64_t>(std::strtoull(offset_text.c_str(), nullptr, 10));
    const std::string final_text = req.header("x-upload-final", "0");
    const bool final = final_text == "1" || final_text == "true";
    const std::string data = req.body_str();
    nlohmann::json result;
    std::string error;
    std::string code;
    if (!files_->upload_chunk(principal->user, *id, offset, data, final, &result, &error,
                              &code)) {
      send_error(resp, error_status(code), error, code);
      return;
    }
    if (final) {
      audit_event(store_, req, principal->user, "files.upload",
                  result.value("path", ""),
                  "bytes=" + std::to_string(result.value("size", std::uint64_t(0))));
    }
    result["ok"] = true;
    send_json(resp, 200, result);
  });
}

void Application::register_process_routes() {
  app_.get("/api/processes", [this](uvcpp::uvcpp_web_request& req,
                                     uvcpp::uvcpp_web_response& resp,
                                     uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "process.read");
    if (!principal) return;
    std::string error;
    nlohmann::json body = process_manager_->snapshot(&error);
    if (!error.empty()) {
      send_error(resp, 500, error, "io_error");
      return;
    }
    body["ok"] = true;
    send_json(resp, 200, body);
  });

  app_.post("/api/processes/:pid/kill", [this](uvcpp::uvcpp_web_request& req,
                                                uvcpp::uvcpp_web_response& resp,
                                                uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "process.kill");
    if (!principal) return;
    const std::string* pid_text = req.param("pid");
    if (pid_text == nullptr || pid_text->empty()) {
      send_error(resp, 400, "pid is required", "bad_request");
      return;
    }
    char* end = nullptr;
    const long parsed = std::strtol(pid_text->c_str(), &end, 10);
    if (end == pid_text->c_str() || parsed <= 0 || parsed > 2147483647L) {
      send_error(resp, 400, "invalid pid", "bad_request");
      return;
    }
    const int pid = static_cast<int>(parsed);
    bool force = false;
    if (!req.body_empty()) {
      const auto body = parse_json(req, resp);
      if (!body) return;
      force = bool_field(*body, "force", false);
    }
    std::string error;
    std::string code;
    if (!process_manager_->kill(pid, force, &error, &code)) {
      int status = 500;
      if (code == "not_found") status = 404;
      else if (code == "protected" || code == "forbidden") status = 403;
      send_error(resp, status, error, code);
      return;
    }
    audit_event(store_, req, principal->user, "process.kill", std::to_string(pid),
                force ? "force" : "term");
    send_json(resp, 200, {{"ok", true}, {"pid", pid}});
  });
}

void Application::register_browser_routes() {
  app_.get("/api/browser/status", [this](uvcpp::uvcpp_web_request& req,
                                          uvcpp::uvcpp_web_response& resp,
                                          uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "browser.use");
    if (!principal) return;
    if (browser_token_.empty()) {
      send_error(resp, 503, "browser agent token is unavailable", "unavailable");
      return;
    }
    std::string host = req.header("host");
    std::string base = host;
    if (!base.empty() && base.front() == '[') {
      const auto close = base.find(']');
      if (close != std::string::npos) base = base.substr(0, close + 1);
    } else {
      const auto colon = base.rfind(':');
      if (colon != std::string::npos) base = base.substr(0, colon);
    }
    if (base.empty()) base = "127.0.0.1";
    const std::string url = "https://" + base + ":8447";
    send_json(resp, 200,
              {{"ok", true},
               {"url", url},
               {"token", browser_token_},
               {"proxyPort", 8447},
               {"agentPort", 18790}});
  });
}

void Application::register_vscode_routes() {
  app_.get("/api/vscode/status", [this](uvcpp::uvcpp_web_request& req,
                                         uvcpp::uvcpp_web_response& resp,
                                         uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "vscode.use");
    if (!principal) return;
    std::string config_path = env_string("UVSCOPE_CODE_SERVER_CONFIG", "");
    if (config_path.empty()) {
      const std::string home = env_string("HOME", "");
      config_path = home + "/.config/code-server/config.yaml";
    }
    std::string password;
    bool hashed = false;
    {
      std::ifstream input(config_path);
      std::string line;
      while (std::getline(input, line)) {
        const std::string trimmed = trim(line);
        if (trimmed.rfind("password:", 0) == 0) {
          password = trim(trimmed.substr(9));
        } else if (trimmed.rfind("hashed-password:", 0) == 0) {
          hashed = true;
        }
      }
    }
    if (password.size() >= 2 &&
        ((password.front() == '"' && password.back() == '"') ||
         (password.front() == '\'' && password.back() == '\''))) {
      password = password.substr(1, password.size() - 2);
    }
    std::string host = req.header("host");
    std::string base = host;
    if (!base.empty() && base.front() == '[') {
      const auto close = base.find(']');
      if (close != std::string::npos) base = base.substr(0, close + 1);
    } else {
      const auto colon = base.rfind(':');
      if (colon != std::string::npos) base = base.substr(0, colon);
    }
    if (base.empty()) base = "127.0.0.1";
    send_json(resp, 200,
              {{"ok", true},
               {"available", !password.empty()},
               {"hashedPassword", hashed},
               {"url", "https://" + base + ":8446/"},
               {"password", password},
               {"configPath", config_path}});
  });
}

void Application::register_ws_routes() {
  auto can_access = [](const WsManager* manager, const std::string& id,
                       const Principal& principal) {
    std::int64_t owner = 0;
    if (manager == nullptr || !manager->owner_of(id, &owner)) return false;
    return principal.user.role == "admin" || owner == principal.user.id;
  };

  app_.post("/api/ws/sessions", [this](uvcpp::uvcpp_web_request& req,
                                       uvcpp::uvcpp_web_response& resp,
                                       uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "websocket", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    WsConnectInput input;
    input.url = string_field(*body, "url");
    input.subprotocol = string_field(*body, "subprotocol");
    input.insecure = bool_field(*body, "insecure", false);
    input.timeout_ms = int_field(*body, "timeoutMs", 15000);
    input.proxy = proxy_field(*body);
    for (const auto& header : header_fields(*body)) {
      input.headers.emplace_back(header.name, header.value);
    }
    if (input.url.empty()) {
      send_error(resp, 400, "url is required", "bad_request");
      return;
    }
    if (!ws_) {
      send_error(resp, 503, "WebSocket sessions are unavailable", "unavailable");
      return;
    }
    std::string error;
    const std::string id =
        ws_->create(principal->user.id, principal->user.username, input, &error);
    if (id.empty()) {
      send_error(resp, 400, error.empty() ? "could not open WebSocket" : error,
                 "ws_failed");
      return;
    }
    nlohmann::json snapshot;
    ws_->session(id, principal->user.id, principal->user.role == "admin", &snapshot);
    send_json(resp, 200, snapshot);
  });

  app_.get("/api/ws/sessions", [this](uvcpp::uvcpp_web_request& req,
                                      uvcpp::uvcpp_web_response& resp,
                                      uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "websocket", "debug");
    if (!principal) return;
    if (!ws_) {
      send_error(resp, 503, "WebSocket sessions are unavailable", "unavailable");
      return;
    }
    const bool all = principal->user.role == "admin" && req.query("all") != nullptr;
    send_json(resp, 200, ws_->sessions(principal->user.id, all));
  });

  app_.get("/api/ws/sessions/:id", [this, can_access](uvcpp::uvcpp_web_request& req,
                                                       uvcpp::uvcpp_web_response& resp,
                                                       uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "websocket", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !can_access(ws_.get(), *id, *principal)) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    nlohmann::json snapshot;
    if (!ws_->session(*id, principal->user.id, principal->user.role == "admin",
                      &snapshot)) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    send_json(resp, 200, snapshot);
  });

  app_.get("/api/ws/sessions/:id/events", [this, can_access](
                                              uvcpp::uvcpp_web_request& req,
                                              uvcpp::uvcpp_web_response& resp,
                                              uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "websocket", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !can_access(ws_.get(), *id, *principal)) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    std::uint64_t after = 0;
    if (const std::string* value = req.query("after")) {
      after = std::strtoull(value->c_str(), nullptr, 10);
    }
    std::size_t limit = 200;
    if (const std::string* value = req.query("limit")) {
      const int parsed = std::atoi(value->c_str());
      if (parsed > 0) limit = static_cast<std::size_t>(parsed);
    }
    nlohmann::json result;
    if (!ws_->events(*id, principal->user.id, principal->user.role == "admin",
                     after, limit, &result)) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.post("/api/ws/sessions/:id/send", [this, can_access](
                                             uvcpp::uvcpp_web_request& req,
                                             uvcpp::uvcpp_web_response& resp,
                                             uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "websocket", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !can_access(ws_.get(), *id, *principal)) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string type = lower(string_field(*body, "type", "text"));
    const std::string encoding = lower(string_field(*body, "encoding", "text"));
    std::string payload = string_field(*body, "payload");
    if (encoding == "hex") {
      const auto decoded = hex_decode(payload);
      if (!decoded) {
        send_error(resp, 400, "payload is not valid hex", "bad_request");
        return;
      }
      payload = *decoded;
    } else if (encoding == "base64") {
      const auto decoded = base64_decode(payload);
      if (!decoded) {
        send_error(resp, 400, "payload is not valid base64", "bad_request");
        return;
      }
      payload = *decoded;
    }
    std::string error;
    if (!ws_->send(*id, principal->user.id, principal->user.role == "admin", type,
                   payload, &error)) {
      send_error(resp, 400, error, "ws_failed");
      return;
    }
    send_json(resp, 200, {{"ok", true}});
  });

  app_.post("/api/ws/sessions/:id/close", [this, can_access](
                                              uvcpp::uvcpp_web_request& req,
                                              uvcpp::uvcpp_web_response& resp,
                                              uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "websocket", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !can_access(ws_.get(), *id, *principal)) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    const int code = int_field(*body, "code", 1000);
    const std::string reason = string_field(*body, "reason");
    std::string error;
    if (!ws_->close(*id, principal->user.id, principal->user.role == "admin", code,
                    reason, &error)) {
      send_error(resp, 400, error, "ws_failed");
      return;
    }
    send_json(resp, 200, {{"ok", true}});
  });

  app_.del("/api/ws/sessions/:id", [this, can_access](uvcpp::uvcpp_web_request& req,
                                                      uvcpp::uvcpp_web_response& resp,
                                                      uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "websocket", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !can_access(ws_.get(), *id, *principal)) {
      send_error(resp, 404, "session not found", "not_found");
      return;
    }
    std::string error;
    if (!ws_->remove(*id, principal->user.id, principal->user.role == "admin",
                     &error)) {
      send_error(resp, 400, error, "ws_failed");
      return;
    }
    send_json(resp, 200, {{"ok", true}});
  });
}

// ---------------------------------------------------------------------------
// QUIC (experimental)
// ---------------------------------------------------------------------------
void Application::register_quic_routes() {
  app_.post("/api/quic/probe", [this](uvcpp::uvcpp_web_request& req,
                                      uvcpp::uvcpp_web_response& resp,
                                      uvcpp::uvcpp_web_next next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    QuicProbeInput input;
    input.host = string_field(*body, "host");
    input.port = int_field(*body, "port", 443);
    input.alpn = string_field(*body, "alpn", "h3");
    input.payload = string_field(*body, "payload");
    input.encoding = lower(string_field(*body, "encoding", "text"));
    input.timeout_ms = int_field(*body, "timeoutMs", 10000);
    input.verify = bool_field(*body, "verify", false);
    if (input.encoding == "hex") {
      const auto decoded = hex_decode(input.payload);
      if (!decoded) {
        send_error(resp, 400, "payload is not valid hex", "bad_request");
        return;
      }
      input.payload = *decoded;
    }
    if (input.host.empty() || input.port <= 0) {
      send_error(resp, 400, "host and port are required", "bad_request");
      return;
    }
    if (!quic_) {
      send_error(resp, 503, "QUIC is unavailable", "unavailable");
      return;
    }
    post_job([this, input] { return JobResult{200, quic_->probe(input)}; }, &resp,
             next);
  });

  app_.get("/api/quic/servers", [this](uvcpp::uvcpp_web_request& req,
                                       uvcpp::uvcpp_web_response& resp,
                                       uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    if (!quic_) {
      send_json(resp, 200, {{"ok", true},
                            {"servers", nlohmann::json::array()},
                            {"available", false},
                            {"reason", QuicManager::unavailable_reason()}});
      return;
    }
    nlohmann::json out = quic_->servers();
    out["available"] = QuicManager::compiled();
    out["reason"] = QuicManager::compiled() ? "" : QuicManager::unavailable_reason();
    send_json(resp, 200, out);
  });

  app_.post("/api/quic/servers", [this](uvcpp::uvcpp_web_request& req,
                                        uvcpp::uvcpp_web_response& resp,
                                        uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    QuicServerConfig config;
    config.name = string_field(*body, "name");
    config.host = string_field(*body, "host", "127.0.0.1");
    config.port = int_field(*body, "port", 4433);
    config.alpn = string_field(*body, "alpn", "h3");
    config.cert_path = string_field(*body, "certPath");
    config.key_path = string_field(*body, "keyPath");
    config.echo = bool_field(*body, "echo", true);
    config.auto_start = bool_field(*body, "start", false);
    if (config.port < 1 || config.port > 65535) {
      send_error(resp, 400, "port must be between 1 and 65535", "bad_request");
      return;
    }
    if (!quic_) {
      send_error(resp, 503, QuicManager::unavailable_reason(), "unsupported");
      return;
    }
    std::string error;
    const auto created = quic_->add_server(config, &error);
    if (created.is_null()) {
      send_error(resp, 400, error.empty() ? "could not create QUIC server" : error,
                 "unsupported");
      return;
    }
    const std::string id = created.value("id", std::string());
    nlohmann::json out = quic_->servers();
    if (config.auto_start && !quic_->start_server(id, &error)) {
      out["warning"] = error;
    }
    send_json(resp, 200, out);
  });

  app_.post("/api/quic/servers/:id/start", [this](uvcpp::uvcpp_web_request& req,
                                                   uvcpp::uvcpp_web_response& resp,
                                                   uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    std::string error;
    if (!id || !quic_ || !quic_->start_server(*id, &error)) {
      send_error(resp, 400, error.empty() ? "could not start QUIC server" : error,
                 "quic_failed");
      return;
    }
    send_json(resp, 200, quic_->servers());
  });

  app_.post("/api/quic/servers/:id/stop", [this](uvcpp::uvcpp_web_request& req,
                                                  uvcpp::uvcpp_web_response& resp,
                                                  uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    std::string error;
    if (!id || !quic_ || !quic_->stop_server(*id, &error)) {
      send_error(resp, 400, error.empty() ? "could not stop QUIC server" : error,
                 "quic_failed");
      return;
    }
    send_json(resp, 200, quic_->servers());
  });

  app_.del("/api/quic/servers/:id", [this](uvcpp::uvcpp_web_request& req,
                                            uvcpp::uvcpp_web_response& resp,
                                            uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    std::string error;
    if (!id || !quic_ || !quic_->remove_server(*id, &error)) {
      send_error(resp, 404, error.empty() ? "QUIC server not found" : error, "not_found");
      return;
    }
    send_json(resp, 200, quic_->servers());
  });

  app_.get("/api/quic/servers/:id/events", [this](uvcpp::uvcpp_web_request& req,
                                                   uvcpp::uvcpp_web_response& resp,
                                                   uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tcpudp", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    std::uint64_t after = 0;
    if (const std::string* value = req.query("after")) {
      after = std::strtoull(value->c_str(), nullptr, 10);
    }
    int limit = 200;
    if (const std::string* value = req.query("limit")) {
      limit = std::atoi(value->c_str());
    }
    if (!id || !quic_) {
      send_error(resp, 404, "QUIC server not found", "not_found");
      return;
    }
    nlohmann::json out = quic_->server_events(*id, after, limit);
    if (out.is_null()) {
      send_error(resp, 404, "QUIC server not found", "not_found");
      return;
    }
    send_json(resp, 200, out);
  });
}

// ---------------------------------------------------------------------------
// Managed certificates
// ---------------------------------------------------------------------------
void Application::register_certificate_routes() {
  app_.get("/api/tls/certificates", [this](uvcpp::uvcpp_web_request& req,
                                           uvcpp::uvcpp_web_response& resp,
                                           uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tls", "debug");
    if (!principal) return;
    if (!certificates_) {
      send_error(resp, 503, "certificate store is unavailable", "unavailable");
      return;
    }
    send_json(resp, 200, certificates_->list());
  });

  // The control plane's own HTTPS certificate. The reverse-proxy editor can
  // reuse these paths directly instead of asking the operator to copy the
  // private key. Only local paths and public certificate metadata are exposed.
  app_.get("/api/tls/workbench",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "proxy", "debug");
             if (!principal) return;
             if (options_.tls_cert.empty() || options_.tls_key.empty()) {
               send_json(resp, 200, {{"ok", true}, {"available", false}});
               return;
             }
             std::error_code cert_ec;
             std::error_code key_ec;
             auto cert_path = std::filesystem::absolute(options_.tls_cert, cert_ec);
             auto key_path = std::filesystem::absolute(options_.tls_key, key_ec);
             if (cert_ec) cert_path = options_.tls_cert;
             if (key_ec) key_path = options_.tls_key;
             nlohmann::json out = {{"ok", true},
                                   {"available", true},
                                   {"source", "workbench"},
                                   {"name", "Workbench HTTPS"},
                                   {"certPath", cert_path.string()},
                                   {"keyPath", key_path.string()}};
             const std::string pem = read_file(cert_path, 4 * 1024 * 1024);
             if (!pem.empty()) {
               std::string error;
               const auto info = inspect_certificate(pem, &error);
               if (info.is_object()) {
                 out["certificate"] = info;
                 out["subject"] = info.value("subject", std::string());
                 out["notAfter"] = info.value("notAfter", std::string());
               }
             }
             send_json(resp, 200, out);
           });

  app_.post("/api/tls/certificates/generate",
            [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                   uvcpp::uvcpp_web_next) {
              const auto principal =
                  auth_.require_module(req, resp, "tls", "admin.settings");
              if (!principal) return;
              if (!certificates_) {
                send_error(resp, 503, "certificate store is unavailable", "unavailable");
                return;
              }
              const auto body = parse_json(req, resp);
              if (!body) return;
              GenerateCertificateInput input;
              input.name = string_field(*body, "name");
              input.common_name = string_field(*body, "commonName");
              input.days = int_field(*body, "days", 365);
              input.key_type = lower(string_field(*body, "keyType", "rsa"));
              input.key_bits = int_field(*body, "keyBits", 2048);
              if (body->contains("sans")) {
                if ((*body)["sans"].is_array()) {
                  for (const auto& item : (*body)["sans"]) {
                    if (item.is_string()) input.sans.push_back(item.get<std::string>());
                  }
                } else if ((*body)["sans"].is_string()) {
                  std::string text = (*body)["sans"].get<std::string>();
                  std::replace(text.begin(), text.end(), '\n', ',');
                  std::string current;
                  for (char c : text) {
                    if (c == ',') {
                      if (!trim(current).empty()) input.sans.push_back(trim(current));
                      current.clear();
                    } else {
                      current.push_back(c);
                    }
                  }
                  if (!trim(current).empty()) input.sans.push_back(trim(current));
                }
              }
              const std::string signed_by =
                  lower(string_field(*body, "signedBy", "self"));
              if (!signed_by.empty() && signed_by != "self" && signed_by != "ca") {
                send_error(resp, 400, "signedBy must be self or ca", "bad_request");
                return;
              }
              std::string error;
              nlohmann::json result;
              if (signed_by == "ca") {
                if (!certificates_->ca_exists()) {
                  send_error(resp, 409, "local CA is not configured", "ca_missing");
                  return;
                }
                if (certificates_->ca_status().value("expired", false)) {
                  send_error(resp, 409, "local CA has expired", "ca_expired");
                  return;
                }
                result = certificates_->issue(input, &error);
              } else {
                result = certificates_->generate(input, &error);
              }
              if (!result.is_object()) {
                send_error(resp, 400, error.empty() ? "could not generate certificate" : error,
                           "certificate_failed");
                return;
              }
              send_json(resp, 200, result);
            });

  app_.get("/api/tls/ca", [this](uvcpp::uvcpp_web_request& req,
                                 uvcpp::uvcpp_web_response& resp,
                                 uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tls", "debug");
    if (!principal) return;
    if (!certificates_) {
      send_error(resp, 503, "certificate store is unavailable", "unavailable");
      return;
    }
    send_json(resp, 200, certificates_->ca_status());
  });

  app_.post("/api/tls/ca", [this](uvcpp::uvcpp_web_request& req,
                                  uvcpp::uvcpp_web_response& resp,
                                  uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tls", "admin.settings");
    if (!principal) return;
    if (!certificates_) {
      send_error(resp, 503, "certificate store is unavailable", "unavailable");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string common_name =
        string_field(*body, "commonName", "uvscope Local CA");
    const int days = int_field(*body, "days", 3650);
    std::string error;
    auto result = certificates_->create_ca(common_name, days, &error);
    if (!result.is_object()) {
      const bool exists = error == "local CA already exists";
      send_error(resp, exists ? 409 : 400,
                 error.empty() ? "could not create the local CA" : error,
                 exists ? "ca_exists" : "ca_failed");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.get("/api/tls/ca/cert",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "tls", "debug");
             if (!principal) return;
             const auto path = certificates_ ? certificates_->ca_cert_path() : std::nullopt;
             const std::string pem = path ? read_file(*path, 4 * 1024 * 1024)
                                          : std::string();
             if (pem.empty()) {
               send_error(resp, 404, "local CA is not configured", "ca_missing");
               return;
             }
             resp.status(200)
                 .set_header("cache-control", "no-store")
                 .set_header("content-type", "application/x-pem-file")
                 .set_header("content-disposition",
                             "attachment; filename=\"uvscope-local-ca.pem\"")
                 .body(pem);
             resp.end();
           });

  app_.post("/api/tls/certificates/:id/renew",
            [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                   uvcpp::uvcpp_web_next) {
              const auto principal =
                  auth_.require_module(req, resp, "tls", "admin.settings");
              if (!principal) return;
              const std::string* id = req.param("id");
              if (!id || !certificates_) {
                send_error(resp, 404, "certificate not found", "not_found");
                return;
              }
              const auto body = parse_json(req, resp);
              if (!body) return;
              const int days = int_field(*body, "days", 365);
              std::string error;
              auto result = certificates_->renew(*id, days, &error);
              if (!result.is_object()) {
                std::string code = "renew_failed";
                int status = 400;
                if (error == "certificate not found") {
                  status = 404;
                  code = "not_found";
                } else if (error == "imported certificates cannot be renewed") {
                  status = 409;
                  code = "not_renewable";
                } else if (error == "local CA is not configured" ||
                           error == "local CA has expired") {
                  status = 409;
                  code = error == "local CA has expired" ? "ca_expired" : "ca_missing";
                }
                send_error(resp, status,
                           error.empty() ? "could not renew the certificate" : error, code);
                return;
              }
              send_json(resp, 200, result);
            });

  app_.post("/api/tls/certificates/import",
            [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                   uvcpp::uvcpp_web_next) {
              const auto principal =
                  auth_.require_module(req, resp, "tls", "admin.settings");
              if (!principal) return;
              if (!certificates_) {
                send_error(resp, 503, "certificate store is unavailable", "unavailable");
                return;
              }
              const auto body = parse_json(req, resp);
              if (!body) return;
              ImportCertificateInput input;
              input.name = string_field(*body, "name");
              input.cert_pem = string_field(*body, "certPem");
              input.key_pem = string_field(*body, "keyPem");
              input.password = string_field(*body, "password");
              std::string error;
              auto result = certificates_->import(input, &error);
              if (!result.is_object()) {
                send_error(resp, 400, error.empty() ? "could not import certificate" : error,
                           "certificate_failed");
                return;
              }
              send_json(resp, 200, result);
            });

  app_.get("/api/tls/certificates/:id", [this](uvcpp::uvcpp_web_request& req,
                                               uvcpp::uvcpp_web_response& resp,
                                               uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "tls", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !certificates_) {
      send_error(resp, 404, "certificate not found", "not_found");
      return;
    }
    const auto result = certificates_->get(*id);
    if (!result.value("ok", false)) {
      send_error(resp, 404, result.value("error", std::string("certificate not found")),
                 "not_found");
      return;
    }
    send_json(resp, 200, result);
  });

  app_.get("/api/tls/certificates/:id/cert",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal = auth_.require_module(req, resp, "tls", "debug");
             if (!principal) return;
             const std::string* id = req.param("id");
             const auto path = id && certificates_ ? certificates_->cert_path(*id)
                                                   : std::nullopt;
             const std::string pem = path ? read_file(*path, 4 * 1024 * 1024) : std::string();
             if (pem.empty()) {
               send_error(resp, 404, "certificate not found", "not_found");
               return;
             }
             resp.status(200)
                 .set_header("cache-control", "no-store")
                 .set_header("content-type", "application/x-pem-file")
                 .set_header("content-disposition",
                             "attachment; filename=\"" + (id ? *id : std::string("cert")) +
                                 "-cert.pem\"")
                 .body(pem);
             resp.end();
           });

  app_.del("/api/tls/certificates/:id",
           [this](uvcpp::uvcpp_web_request& req, uvcpp::uvcpp_web_response& resp,
                  uvcpp::uvcpp_web_next) {
             const auto principal =
                 auth_.require_module(req, resp, "tls", "admin.settings");
             if (!principal) return;
             const std::string* id = req.param("id");
             if (!id || !certificates_) {
               send_error(resp, 404, "certificate not found", "not_found");
               return;
             }
             const auto cert_path = certificates_->cert_path(*id);
             const auto key_path = certificates_->key_path(*id);
             for (const auto& proxy : store_.proxies()) {
               if ((cert_path && proxy.cert_path == *cert_path) ||
                   (key_path && proxy.key_path == *key_path)) {
                 send_error(resp, 409,
                            "certificate is used by reverse proxy: " + proxy.name,
                            "certificate_in_use");
                 return;
               }
             }
             std::string error;
             if (!certificates_->remove(*id, &error)) {
               send_error(resp, 404, error, "not_found");
               return;
             }
             send_json(resp, 200, {{"ok", true}});
           });
}

// ---------------------------------------------------------------------------
// Reverse proxies
// ---------------------------------------------------------------------------
nlohmann::json Application::proxy_view() const {
  nlohmann::json runtime = proxies_ ? proxies_->snapshot() : nlohmann::json::array();
  std::map<std::string, nlohmann::json> by_id;
  for (const auto& item : runtime) by_id[item.value("id", std::string())] = item;
  nlohmann::json out = nlohmann::json::array();
  for (const auto& config : store_.proxies()) {
    nlohmann::json item = {{"id", config.id},
                           {"name", config.name},
                           {"listenHost", config.listen_host},
                           {"listenPort", config.listen_port},
                           {"target", config.target},
                           {"upstreams", proxy_upstreams_json(config.upstreams)},
                           {"retries", config.retries},
                           {"connectTimeoutMs", config.connect_timeout_ms},
                           {"requestTimeoutMs", config.request_timeout_ms},
                           {"workers", config.workers},
                           {"breakerThreshold", config.breaker_threshold},
                           {"breakerCooldownMs", config.breaker_cooldown_ms},
                           {"isolated", config.isolated},
                           {"configVersion", 0},
                           {"autoStart", config.auto_start},
                           {"tls", config.tls},
                           {"certConfigured", !config.cert_path.empty()},
                           {"certPath", config.cert_path},
                           {"keyPath", config.key_path},
                           {"rules", proxy_rules_json(config.rules)},
                           {"running", false},
                           {"requests", 0},
                           {"errors", 0},
                           {"lastError", ""}};
    if (by_id.count(config.id)) item.update(by_id[config.id]);
    out.push_back(item);
  }
  return out;
}

void Application::register_proxy_routes() {
  app_.get("/api/proxies", [this](uvcpp::uvcpp_web_request& req,
                                  uvcpp::uvcpp_web_response& resp,
                                  uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "dashboard");
    if (!principal) return;
    send_json(resp, 200, {{"ok", true}, {"proxies", proxy_view()}});
  });

  app_.post("/api/proxies", [this](uvcpp::uvcpp_web_request& req,
                                   uvcpp::uvcpp_web_response& resp,
                                   uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "proxy", "debug");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    ProxyConfig config;
    config.id = string_field(*body, "id");
    if (config.id.empty()) config.id = make_id();
    config.name = string_field(*body, "name");
    config.listen_host = string_field(*body, "listenHost", "127.0.0.1");
    config.listen_port = int_field(*body, "listenPort", 0);
    config.target = string_field(*body, "target");
    config.auto_start = bool_field(*body, "autoStart", false);
    config.tls = bool_field(*body, "tls", false);
    config.cert_path = string_field(*body, "certPath");
    config.key_path = string_field(*body, "keyPath");
    const auto existing = store_.proxy(config.id);
    if (body->contains("upstreams")) {
      if (!(*body)["upstreams"].is_array()) {
        send_error(resp, 400, "upstreams must be an array", "bad_request");
        return;
      }
      std::size_t index = 0;
      for (const auto& item : (*body)["upstreams"]) {
        ++index;
        if (!item.is_object()) {
          send_error(resp, 400, "upstream " + std::to_string(index) + " must be an object",
                     "bad_request");
          return;
        }
        ProxyUpstream upstream;
        upstream.url = trim(string_field(item, "url"));
        upstream.weight = int_field(item, "weight", 1);
        const ParsedUrl parsed = parse_url(upstream.url);
        if (!parsed.valid || (parsed.scheme != "http" && parsed.scheme != "https")) {
          send_error(resp, 400,
                     "upstream " + std::to_string(index) +
                         " must be a valid http:// or https:// URL",
                     "bad_request");
          return;
        }
        if (upstream.weight < 1 || upstream.weight > 1000) {
          send_error(resp, 400,
                     "upstream " + std::to_string(index) + " weight must be 1-1000",
                     "bad_request");
          return;
        }
        if (config.upstreams.size() >= 16) {
          send_error(resp, 400, "at most 16 upstreams are allowed", "bad_request");
          return;
        }
        config.upstreams.push_back(std::move(upstream));
      }
    } else if (existing) {
      config.upstreams = existing->upstreams;
    }
    config.retries = body->contains("retries") ? int_field(*body, "retries", 0)
                                               : (existing ? existing->retries : 0);
    if (config.retries < 0 || config.retries > 3) {
      send_error(resp, 400, "retries must be between 0 and 3", "bad_request");
      return;
    }
    config.connect_timeout_ms =
        body->contains("connectTimeoutMs")
            ? int_field(*body, "connectTimeoutMs", 15000)
            : (existing ? existing->connect_timeout_ms : 15000);
    if (config.connect_timeout_ms < 100 || config.connect_timeout_ms > 120000) {
      send_error(resp, 400, "connectTimeoutMs must be between 100 and 120000", "bad_request");
      return;
    }
    config.request_timeout_ms =
        body->contains("requestTimeoutMs")
            ? int_field(*body, "requestTimeoutMs", 30000)
            : (existing ? existing->request_timeout_ms : 30000);
    if (config.request_timeout_ms < 100 || config.request_timeout_ms > 300000) {
      send_error(resp, 400, "requestTimeoutMs must be between 100 and 300000", "bad_request");
      return;
    }
    config.workers = body->contains("workers") ? int_field(*body, "workers", 4)
                                               : (existing ? existing->workers : 4);
    if (config.workers < 1 || config.workers > 16) {
      send_error(resp, 400, "workers must be between 1 and 16", "bad_request");
      return;
    }
    config.breaker_threshold =
        body->contains("breakerThreshold")
            ? int_field(*body, "breakerThreshold", 5)
            : (existing ? existing->breaker_threshold : 5);
    if (config.breaker_threshold < 0 || config.breaker_threshold > 100) {
      send_error(resp, 400, "breakerThreshold must be between 0 and 100", "bad_request");
      return;
    }
    config.breaker_cooldown_ms =
        body->contains("breakerCooldownMs")
            ? int_field(*body, "breakerCooldownMs", 30000)
            : (existing ? existing->breaker_cooldown_ms : 30000);
    if (config.breaker_cooldown_ms < 1000 || config.breaker_cooldown_ms > 300000) {
      send_error(resp, 400, "breakerCooldownMs must be between 1000 and 300000",
                 "bad_request");
      return;
    }
    config.isolated = body->contains("isolated")
                          ? bool_field(*body, "isolated", false)
                          : (existing ? existing->isolated : false);
    if (existing && existing->isolated != config.isolated && proxies_->is_running(config.id)) {
      send_error(resp, 409,
                 "stop the proxy before changing isolated mode", "proxy_running");
      return;
    }
    if (config.target.empty() && !config.upstreams.empty()) {
      config.target = config.upstreams.front().url;
    }
    if (config.name.empty()) config.name = "Proxy " + std::to_string(config.listen_port);
    if (config.listen_port < 1 || config.listen_port > 65535) {
      send_error(resp, 400, "listenPort must be between 1 and 65535", "bad_request");
      return;
    }
    if (!parse_url(config.target).valid) {
      send_error(resp, 400, "target must be a valid http:// or https:// URL", "bad_request");
      return;
    }
    if (body->contains("rules")) {
      std::string rules_error;
      config.rules = proxy_rules_field(*body, &rules_error);
      if (!rules_error.empty()) {
        send_error(resp, 400, rules_error, "bad_request");
        return;
      }
    } else if (existing) {
      config.rules = existing->rules;
    }
    if (existing) config.created_at = existing->created_at;
    // Refuse accidental duplicate listeners.
    for (const auto& other : store_.proxies()) {
      if (other.id != config.id && other.listen_port == config.listen_port &&
          lower(other.listen_host) == lower(config.listen_host)) {
        send_error(resp, 409, "another proxy already uses this listen address", "port_in_use");
        return;
      }
    }
    std::string error;
    if (!proxies_->reload(config, &error)) {
      send_error(resp, 400, error, "proxy_save_failed");
      return;
    }
    audit_event(store_, req, principal->user,
                existing ? "proxy.update" : "proxy.create", config.name,
                config.listen_host + ":" + std::to_string(config.listen_port));
    const bool should_start = bool_field(*body, "start", false);
    // reload() restarts a running proxy in place; only start when it is still
    // stopped, otherwise this would report a spurious "already running".
    if (should_start && !proxies_->is_running(config.id) &&
        !proxies_->start(config.id, &error)) {
      supervise_proxy(config, false);
      send_json(resp, 200, {{"ok", true}, {"warning", error}, {"proxies", proxy_view()}});
      return;
    }
    supervise_proxy(config, should_start || proxies_->is_running(config.id));
    send_json(resp, 200, {{"ok", true}, {"proxies", proxy_view()}});
  });

  app_.del("/api/proxies/:id", [this](uvcpp::uvcpp_web_request& req,
                                      uvcpp::uvcpp_web_response& resp,
                                      uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "proxy", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (id == nullptr) {
      send_error(resp, 400, "proxy id is required", "bad_request");
      return;
    }
    const auto existing = store_.proxy(*id);
    std::string error;
    // Remove the desired-state entry first: otherwise the supervisor watchdog
    // can restart the runtime between stop() and unregister_service().
    if (supervisor_) supervisor_->unregister_service(*id);
    proxies_->stop(*id, nullptr);
    if (!store_.delete_proxy(*id, &error)) {
      send_error(resp, 500, error);
      return;
    }
    audit_event(store_, req, principal->user, "proxy.delete",
                existing ? existing->name : *id, "");
    send_json(resp, 200, {{"ok", true}, {"proxies", proxy_view()}});
  });

  app_.post("/api/proxies/:id/start", [this](uvcpp::uvcpp_web_request& req,
                                             uvcpp::uvcpp_web_response& resp,
                                             uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "proxy", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (id == nullptr) {
      send_error(resp, 400, "proxy id is required", "bad_request");
      return;
    }
    std::string error;
    if (!proxies_->start(*id, &error)) {
      send_error(resp, 502, error, "proxy_start_failed");
      return;
    }
    const auto existing = store_.proxy(*id);
    if (supervisor_) supervisor_->set_desired(*id, true);
    audit_event(store_, req, principal->user, "proxy.start",
                existing ? existing->name : *id, "");
    send_json(resp, 200, {{"ok", true}, {"proxies", proxy_view()}});
  });

  app_.post("/api/proxies/:id/stop", [this](uvcpp::uvcpp_web_request& req,
                                            uvcpp::uvcpp_web_response& resp,
                                            uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "proxy", "debug");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (id == nullptr) {
      send_error(resp, 400, "proxy id is required", "bad_request");
      return;
    }
    std::string error;
    if (!proxies_->stop(*id, &error)) {
      send_error(resp, 400, error, "proxy_stop_failed");
      return;
    }
    const auto existing = store_.proxy(*id);
    if (supervisor_) supervisor_->set_desired(*id, false);
    audit_event(store_, req, principal->user, "proxy.stop",
                existing ? existing->name : *id, "");
    send_json(resp, 200, {{"ok", true}, {"proxies", proxy_view()}});
  });

  app_.get("/api/proxies/:id/logs", [this](uvcpp::uvcpp_web_request& req,
                                           uvcpp::uvcpp_web_response& resp,
                                           uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "dashboard");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (id == nullptr) {
      send_error(resp, 400, "proxy id is required", "bad_request");
      return;
    }
    std::uint64_t after = 0;
    if (const std::string* value = req.query("after")) after = std::strtoull(value->c_str(), nullptr, 10);
    int limit = 100;
    if (const std::string* value = req.query("limit")) limit = std::atoi(value->c_str());
    send_json(resp, 200, {{"ok", true}, {"logs", proxies_->logs(*id, after, limit)}});
  });

  // Host firewall helper for a proxy listener. Detection is read-only; the
  // allow action runs `ufw`/`firewall-cmd` on the thread pool, without a shell,
  // and reports the exact command when non-interactive sudo is not permitted.
  app_.get("/api/firewall", [this](uvcpp::uvcpp_web_request& req,
                                   uvcpp::uvcpp_web_response& resp,
                                   uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require_module(req, resp, "proxy", "debug");
    if (!principal) return;
    send_json(resp, 200, firewall_status_json());
  });

  app_.post("/api/firewall/allow", [this](uvcpp::uvcpp_web_request& req,
                                          uvcpp::uvcpp_web_response& resp,
                                          uvcpp::uvcpp_web_next next) {
    const auto principal = auth_.require_module(req, resp, "proxy", "admin.settings");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const int port = int_field(*body, "port", 0);
    if (port < 1 || port > 65535) {
      send_error(resp, 400, "port must be between 1 and 65535", "bad_request");
      return;
    }
    const std::string protocol = lower(string_field(*body, "protocol", "tcp"));
    if (protocol != "tcp") {
      send_error(resp, 400, "only tcp is supported", "bad_request");
      return;
    }
    const User user = principal->user;
    const std::string peer_ip = req.peer_ip();
    const std::string target = std::to_string(port) + "/" + protocol;
    const bool queued = post_job(
        [port]() {
          const auto result = firewall_allow_tcp(port);
          nlohmann::json payload = {{"ok", true},
                                    {"supported", result.supported},
                                    {"applied", result.applied},
                                    {"requiresElevation", result.requires_elevation},
                                    {"tool", result.tool},
                                    {"command", result.command},
                                    {"output", result.output}};
          if (!result.error.empty()) payload["error"] = result.error;
          return JobResult{200, std::move(payload)};
        },
        &resp, next,
        [this, user, peer_ip, target](JobResult& result) {
          const bool applied = result.body.value("applied", false);
          const bool elevation = result.body.value("requiresElevation", false);
          std::string detail = applied ? "applied" : (elevation ? "requires_elevation" : "failed");
          if (result.body.contains("error") && result.body["error"].is_string()) {
            detail += ": " + result.body["error"].get<std::string>();
          }
          store_.audit(user.id, user.username, "firewall.allow", target, detail, peer_ip);
        });
    if (!queued) return;
  });
}

// ---------------------------------------------------------------------------
// Admin
// ---------------------------------------------------------------------------
void Application::register_admin_routes() {
  app_.get("/api/supervisor", [this](uvcpp::uvcpp_web_request& req,
                                     uvcpp::uvcpp_web_response& resp,
                                     uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    if (!supervisor_) {
      send_json(resp, 200, {{"ok", true}, {"services", nlohmann::json::array()}});
      return;
    }
    send_json(resp, 200, supervisor_->snapshot());
  });

  app_.get("/api/supervisor/events", [this](uvcpp::uvcpp_web_request& req,
                                            uvcpp::uvcpp_web_response& resp,
                                            uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    std::uint64_t after = 0;
    if (const std::string* value = req.query("after")) {
      after = std::strtoull(value->c_str(), nullptr, 10);
    }
    int limit = 200;
    if (const std::string* value = req.query("limit")) {
      limit = std::atoi(value->c_str());
    }
    if (!supervisor_) {
      send_json(resp, 200, {{"ok", true}, {"events", nlohmann::json::array()}});
      return;
    }
    send_json(resp, 200, supervisor_->events(after, limit));
  });

  app_.post("/api/supervisor/:id/restart", [this](uvcpp::uvcpp_web_request& req,
                                                   uvcpp::uvcpp_web_response& resp,
                                                   uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !supervisor_ || !supervisor_->restart(*id)) {
      send_error(resp, 404, "supervised service not found", "not_found");
      return;
    }
    send_json(resp, 200, {{"ok", true}});
  });

  app_.post("/api/supervisor/:id/stop-runtime", [this](uvcpp::uvcpp_web_request& req,
                                                        uvcpp::uvcpp_web_response& resp,
                                                        uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    const std::string* id = req.param("id");
    if (!id || !supervisor_ || !supervisor_->stop_runtime(*id)) {
      send_error(resp, 404, "supervised service not found", "not_found");
      return;
    }
    send_json(resp, 200, {{"ok", true}});
  });

  app_.get("/api/audit", [this](uvcpp::uvcpp_web_request& req,
                                uvcpp::uvcpp_web_response& resp,
                                uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.users");
    if (!principal) return;
    std::int64_t after = 0;
    if (const std::string* value = req.query("after")) {
      after = std::strtoll(value->c_str(), nullptr, 10);
    }
    int limit = 200;
    if (const std::string* value = req.query("limit")) {
      const int parsed = std::atoi(value->c_str());
      if (parsed > 0) limit = parsed;
    }
    nlohmann::json entries = nlohmann::json::array();
    for (const auto& entry : store_.audit_entries(after, limit)) {
      entries.push_back({{"id", entry.id},
                         {"at", entry.at},
                         {"userId", entry.user_id},
                         {"username", entry.username},
                         {"action", entry.action},
                         {"target", entry.target},
                         {"detail", entry.detail},
                         {"ip", entry.ip}});
    }
    send_json(resp, 200, {{"ok", true}, {"entries", entries}});
  });

  app_.get("/api/backup", [this](uvcpp::uvcpp_web_request& req,
                                 uvcpp::uvcpp_web_response& resp,
                                 uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    const auto path = options_.data_dir / ("backup-" + random_hex(8) + ".db");
    std::string error;
    if (!store_.backup_database(path.string(), &error)) {
      send_error(resp, 500, error.empty() ? "could not create the backup" : error,
                 "backup_failed");
      return;
    }
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) {
      std::filesystem::remove(path, ec);
      send_error(resp, 500, "could not read the backup file", "backup_failed");
      return;
    }
    audit_event(store_, req, principal->user, "backup.download", "",
                std::to_string(size) + " bytes");
    resp.set_header("content-type", "application/octet-stream")
        .set_header("content-disposition", "attachment; filename=\"uvscope-backup.db\"")
        .set_header("cache-control", "no-store");
    resp.send_file(path.string(), static_cast<std::int64_t>(size),
                   [path](int, std::uint64_t) {
                     std::error_code remove_ec;
                     std::filesystem::remove(path, remove_ec);
                   });
  });

  app_.post("/api/backup/restore", [this](uvcpp::uvcpp_web_request& req,
                                          uvcpp::uvcpp_web_response& resp,
                                          uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    if (req.body_size() < 512) {
      send_error(resp, 400, "the uploaded database is too small", "bad_request");
      return;
    }
    if (req.body_size() > 64 * 1024 * 1024) {
      send_error(resp, 413, "the uploaded database exceeds 64 MiB", "too_large");
      return;
    }
    const std::string data(req.body_data(), req.body_size());
    const std::string magic("SQLite format 3\0", 16);
    if (data.compare(0, magic.size(), magic) != 0) {
      send_error(resp, 400, "the upload is not a SQLite database", "bad_request");
      return;
    }
    const auto path = options_.data_dir / "uvscope.db.restore";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.close();
    if (!out) {
      send_error(resp, 500, "could not stage the restore", "restore_failed");
      return;
    }
    audit_event(store_, req, principal->user, "backup.restore", "",
                std::to_string(data.size()) + " bytes");
    send_json(resp, 200, {{"ok", true},
                          {"restartRequired", true},
                          {"size", data.size()}});
  });

  app_.get("/api/settings", [this](uvcpp::uvcpp_web_request& req,
                                   uvcpp::uvcpp_web_response& resp,
                                   uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    send_json(resp, 200,
              {{"ok", true},
               {"modules", store_.module_states()},
               {"settings",
                {{"autoUpdateCheck", store_.setting("update.auto", "1") == "1"},
                 {"updateIntervalHours", std::atoi(store_.setting("update.interval", "24").c_str())},
                 {"repo", UVSCOPE_GITHUB_URL},
                 {"dataDir", store_.database_path().parent_path().string()}}}});
  });

  app_.put("/api/settings", [this](uvcpp::uvcpp_web_request& req,
                                   uvcpp::uvcpp_web_response& resp,
                                   uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.settings");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    std::string error;
    if (body->contains("autoUpdateCheck") && (*body)["autoUpdateCheck"].is_boolean()) {
      store_.set_setting("update.auto", (*body)["autoUpdateCheck"].get<bool>() ? "1" : "0", &error);
    }
    if (body->contains("updateIntervalHours") && (*body)["updateIntervalHours"].is_number_integer()) {
      const int hours = std::max(1, std::min(168, (*body)["updateIntervalHours"].get<int>()));
      store_.set_setting("update.interval", std::to_string(hours), &error);
    }
    if (body->contains("modules") && (*body)["modules"].is_object()) {
      for (auto it = (*body)["modules"].begin(); it != (*body)["modules"].end(); ++it) {
        if (!it.value().is_boolean()) continue;
        if (!module_id_valid(it.key()) || it.key() == "all") continue;
        if (!store_.set_module_enabled(it.key(), it.value().get<bool>(), &error)) {
          send_error(resp, 400, error, "settings_save_failed");
          return;
        }
        if (it.key() == "terminal" && !it.value().get<bool>() && terminal_) {
          unsupervise_terminals();
          terminal_->close_all();
        }
      }
    }
    audit_event(store_, req, principal->user, "settings.update", "", "");
    send_json(resp, 200, {{"ok", true}, {"modules", store_.module_states()}});
  });

  app_.get("/api/users", [this](uvcpp::uvcpp_web_request& req,
                                uvcpp::uvcpp_web_response& resp,
                                uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.users");
    if (!principal) return;
    nlohmann::json users = nlohmann::json::array();
    for (const auto& user : store_.list_users()) users.push_back(user_json(user));
    send_json(resp, 200, {{"ok", true}, {"users", users}});
  });

  app_.post("/api/users", [this](uvcpp::uvcpp_web_request& req,
                                 uvcpp::uvcpp_web_response& resp,
                                 uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.users");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string username = string_field(*body, "username");
    const std::string password = string_field(*body, "password");
    const std::string role = string_field(*body, "role", "viewer");
    std::string error;
    if (!store_.create_user(username, password, role, &error)) {
      send_error(resp, 400, error, "user_create_failed");
      return;
    }
    const auto created = store_.user_by_username(username);
    if (created && (body->contains("permissions") || body->contains("fileRoots"))) {
      std::string access_error;
      if (!store_.set_user_access(
              created->id,
              body->contains("permissions") ? (*body)["permissions"] : nlohmann::json::object(),
              body->contains("fileRoots") ? (*body)["fileRoots"] : nlohmann::json::array(),
              &access_error)) {
        send_error(resp, 400, access_error, "user_access_failed");
        return;
      }
    }
    audit_event(store_, req, principal->user, "user.create", username, "role=" + role);
    const auto refreshed = store_.user_by_username(username);
    send_json(resp, 201, {{"ok", true}, {"user", refreshed ? user_json(*refreshed) : nlohmann::json()}});
  });

  app_.patch("/api/users/:id", [this](uvcpp::uvcpp_web_request& req,
                                      uvcpp::uvcpp_web_response& resp,
                                      uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.users");
    if (!principal) return;
    const std::string* id_text = req.param("id");
    if (id_text == nullptr) {
      send_error(resp, 400, "user id is required", "bad_request");
      return;
    }
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::int64_t id = std::strtoll(id_text->c_str(), nullptr, 10);
    std::optional<std::string> role;
    if (body->contains("role") && (*body)["role"].is_string()) role = (*body)["role"].get<std::string>();
    std::optional<bool> enabled;
    if (body->contains("enabled") && (*body)["enabled"].is_boolean()) {
      enabled = (*body)["enabled"].get<bool>();
    }
    if (id == principal->user.id && enabled && !*enabled) {
      send_error(resp, 400, "you cannot disable your own account", "self_disable");
      return;
    }
    std::optional<std::string> password;
    if (body->contains("password") && (*body)["password"].is_string() &&
        !(*body)["password"].get<std::string>().empty()) {
      password = (*body)["password"].get<std::string>();
    }
    std::string error;
    const auto before = store_.user_by_id(id);
    if (!store_.update_user(id, role, enabled, password, &error)) {
      send_error(resp, 400, error, "user_update_failed");
      return;
    }
    if (before && (body->contains("permissions") || body->contains("fileRoots"))) {
      if (!store_.set_user_access(
              id,
              body->contains("permissions") ? (*body)["permissions"] : nlohmann::json(before->permissions),
              body->contains("fileRoots") ? (*body)["fileRoots"] : nlohmann::json(before->file_roots),
              &error)) {
        send_error(resp, 400, error, "user_access_failed");
        return;
      }
    }
    const auto updated = store_.user_by_id(id);
    audit_event(store_, req, principal->user, "user.update",
                updated ? updated->username : std::to_string(id), "admin.users");
    send_json(resp, 200, {{"ok", true}, {"user", updated ? user_json(*updated) : nlohmann::json()}});
  });

  app_.del("/api/users/:id", [this](uvcpp::uvcpp_web_request& req,
                                    uvcpp::uvcpp_web_response& resp,
                                    uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.users");
    if (!principal) return;
    const std::string* id_text = req.param("id");
    if (id_text == nullptr) {
      send_error(resp, 400, "user id is required", "bad_request");
      return;
    }
    const std::int64_t id = std::strtoll(id_text->c_str(), nullptr, 10);
    if (id == principal->user.id) {
      send_error(resp, 400, "you cannot delete your own account", "self_delete");
      return;
    }
    const auto target_user = store_.user_by_id(id);
    std::string error;
    if (!store_.delete_user(id, &error)) {
      send_error(resp, 400, error, "user_delete_failed");
      return;
    }
    audit_event(store_, req, principal->user, "user.delete",
                target_user ? target_user->username : std::to_string(id), "");
    send_ok(resp);
  });

  app_.post("/api/reset", [this](uvcpp::uvcpp_web_request& req,
                                 uvcpp::uvcpp_web_response& resp,
                                 uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "admin.reset");
    if (!principal) return;
    const auto body = parse_json(req, resp);
    if (!body) return;
    const std::string module = string_field(*body, "module", "all");
    if (!module_id_valid(module)) {
      send_error(resp, 400, "unknown module", "bad_request");
      return;
    }
    std::string error;
    // Every service class is supervised now, so a reset must unregister the
    // desired-state entries before it tears the runtimes down; otherwise the
    // watchdog keeps resurrecting services whose config was just deleted.
    auto unregister_kind = [this](const std::string& kind) {
      if (supervisor_) supervisor_->unregister_kind(kind);
    };
    auto remove_runtimes = [this] {
      if (transport_) {
        const auto state = transport_->listeners();
        for (const auto& item : state.value("listeners", nlohmann::json::array())) {
          transport_->remove_listener(item.value("id", std::string()), nullptr);
        }
      }
      if (socks5_) {
        const auto state = socks5_->servers();
        for (const auto& item : state.value("servers", nlohmann::json::array())) {
          socks5_->remove_server(item.value("id", std::string()), nullptr);
        }
      }
    };
    if (module == "all") {
      unregister_kind("proxy");
      unregister_kind("listener");
      unregister_kind("socks5");
      unregister_kind("terminal");
      if (terminal_) terminal_->close_all();
      remove_runtimes();
      if (proxies_) proxies_->stop_all();
      if (!store_.reset_database(&error)) {
        send_error(resp, 500, "database reset failed: " + error, "reset_failed");
        return;
      }
      proxies_.reset(new ProxyManager(store_, options_.self_path));
      Auth::clear_cookie(resp);
      send_json(resp, 200, {{"ok", true}, {"setupRequired", true}});
      return;
    }
    if (module == "proxy") {
      unregister_kind("proxy");
      if (proxies_) proxies_->stop_all();
    }
    if (module == "tcpudp") {
      unregister_kind("listener");
      unregister_kind("socks5");
      remove_runtimes();
    }
    if (module == "terminal") {
      unregister_kind("terminal");
      if (terminal_) terminal_->close_all();
    }
    if (!store_.reset_module(module, &error)) {
      send_error(resp, 500, error, "reset_failed");
      return;
    }
    send_json(resp, 200, {{"ok", true}, {"module", module}});
  });
}

// ---------------------------------------------------------------------------
// Updates / about
// ---------------------------------------------------------------------------
nlohmann::json Application::github_get(const std::string& api_path, int* error_code,
                                       std::string* error) const {
  if (error_code) *error_code = 0;
  uvcpp::uvcpp_ssl_context ssl(uvcpp::tls_mode::CLIENT, uvcpp::tls_version::TLS_1_2);
  const std::string ca = find_ca_bundle(executable_dir(nullptr));
  if (!ca.empty()) ssl.load_ca_file(ca);
  ssl.set_verify_mode(uvcpp::tls_verify_mode::PEER_STRICT);
  uvcpp::uvcpp_http_client client;
  client.set_ssl_context(&ssl);
#if UVCPP_ZLIB_ENABLE
  client.set_compression_enabled(true);
#endif
  int rc = client.connect_wait("api.github.com", 443, 12000);
  if (rc != 0) {
    if (error_code) *error_code = rc;
    if (error) *error = uv_error_string(rc);
    return nullptr;
  }
  uvcpp::uvcpp_http_request request = uvcpp::uvcpp_http_request::make_get(api_path);
  request.set_header("user-agent", "uvscope/" UVSCOPE_VERSION);
  request.set_header("accept", "application/vnd.github+json");
  uvcpp::uvcpp_http_response response;
  rc = client.send_wait_ssl(request, response, 15000);
  if (rc != 0) {
    if (error_code) *error_code = rc;
    if (error) *error = uv_error_string(rc);
    return nullptr;
  }
  if (static_cast<int>(response.status_code) < 200 || static_cast<int>(response.status_code) >= 300) {
    if (error) {
      *error = "GitHub API returned HTTP " + std::to_string(static_cast<int>(response.status_code));
    }
    return nullptr;
  }
  nlohmann::json parsed = nlohmann::json::parse(response.body.to_string(), nullptr, false);
  if (parsed.is_discarded()) {
    if (error) *error = "GitHub API returned invalid JSON";
    return nullptr;
  }
  return parsed;
}

nlohmann::json Application::update_payload() {
  nlohmann::json out = {{"ok", true},
                        {"currentVersion", UVSCOPE_VERSION},
                        {"latestVersion", UVSCOPE_VERSION},
                        {"updateAvailable", false},
                        {"checkedAt", now_iso8601()},
                        {"repository", UVSCOPE_GITHUB_URL}};
  int rc = 0;
  std::string error;
  const std::string releases_path =
      "/repos/" UVSCOPE_GITHUB_OWNER "/" UVSCOPE_GITHUB_REPO "/releases/latest";
  nlohmann::json release = github_get(releases_path, &rc, &error);
  if (release.is_object()) {
    const std::string tag = release.value("tag_name", std::string());
    const std::string name = release.value("name", tag);
    const std::string notes = release.value("body", std::string());
    out["latestVersion"] = tag;
    out["releaseName"] = name;
    out["releaseNotes"] = notes.size() > 12000 ? notes.substr(0, 12000) : notes;
    out["publishedAt"] = release.value("published_at", std::string());
    out["htmlUrl"] = release.value("html_url", UVSCOPE_GITHUB_URL);
    out["updateAvailable"] = version_newer(tag, UVSCOPE_VERSION);
  } else {
    out["ok"] = false;
    out["error"] = error.empty() ? "update lookup failed" : error;
  }

  const std::string repo_path = "/repos/" UVSCOPE_GITHUB_OWNER "/" UVSCOPE_GITHUB_REPO;
  nlohmann::json repo = github_get(repo_path, &rc, &error);
  if (repo.is_object()) {
    out["starCount"] = repo.value("stargazers_count", 0);
    out["forks"] = repo.value("forks_count", 0);
    out["openIssues"] = repo.value("open_issues_count", 0);
    out["repoDescription"] = repo.value("description", std::string());
  }

  {
    std::lock_guard<std::mutex> lock(update_mutex_);
    update_cache_ = out;
    update_checked_at_ = now_unix();
    if (repo.is_object()) repo_cache_ = repo;
  }
  return out;
}

void Application::register_update_routes() {
  app_.get("/api/about", [this](uvcpp::uvcpp_web_request& req,
                                uvcpp::uvcpp_web_response& resp,
                                uvcpp::uvcpp_web_next) {
    const auto principal = auth_.require(req, resp, "about");
    if (!principal) return;
    std::int64_t stars = 0;
    {
      std::lock_guard<std::mutex> lock(update_mutex_);
      if (repo_cache_.is_object()) stars = repo_cache_.value("stargazers_count", 0LL);
    }
    send_json(resp, 200,
              {{"ok", true},
               {"name", "uvscope"},
               {"version", UVSCOPE_VERSION},
               {"libuvcpp", uvcpp::version_string()},
               {"libuv", libuv_version_string()},
               {"platform", platform_name()},
               {"license", "MIT"},
               {"repository", UVSCOPE_GITHUB_URL},
               {"issues", std::string(UVSCOPE_GITHUB_URL) + "/issues"},
               {"starCount", stars},
               {"description",
                "A libuvcpp-powered multi-protocol web debugging workbench and gateway"},
               {"modules", store_.module_states()},
               {"capabilities",
                {"HTTP/1.1 debugger", "HTTP/2 preference (experimental)", "HTTP/3 preference (experimental)",
                 "TCP probe", "UDP datagram probe", "WebSocket console", "TLS certificate decoder",
                 "SOAP/WSDL workbench", "HTTP reverse proxy", "SQLite auth and RBAC"}}});
  });

  app_.get("/api/update/check", [this](uvcpp::uvcpp_web_request& req,
                                       uvcpp::uvcpp_web_response& resp,
                                       uvcpp::uvcpp_web_next next) {
    const auto principal = auth_.require(req, resp, "about");
    if (!principal) return;
    const std::string* force = req.query("force");
    {
      std::lock_guard<std::mutex> lock(update_mutex_);
      if ((force == nullptr || *force != "1") && update_cache_.is_object() &&
          !update_cache_.empty() && now_unix() - update_checked_at_ < 900) {
        nlohmann::json cached = update_cache_;
        cached["cached"] = true;
        send_json(resp, 200, cached);
        return;
      }
    }
    post_job([this] { return JobResult{200, update_payload()}; }, &resp, next);
  });
}

// ---------------------------------------------------------------------------
// Jobs and history
// ---------------------------------------------------------------------------
bool Application::post_job(std::function<JobResult()> work, uvcpp::uvcpp_web_response* resp,
                           uvcpp::uvcpp_web_next next,
                           std::function<void(JobResult&)> after) {
  auto* done = new JobResult();
  auto* req = new uvcpp::uvcpp_work();
  if (req->init() != 0) {
    delete req;
    delete done;
    send_error(*resp, 500, "could not initialize background work", "internal_error");
    return false;
  }
  const int rc = req->queue_work(
      app_.loop(), [job = std::move(work), done](uvcpp::uvcpp_work*) {
        try {
          *done = job();
        } catch (const std::exception& ex) {
          done->status = 500;
          done->body = {{"ok", false}, {"error", std::string("background job failed: ") + ex.what()}};
        } catch (...) {
          done->status = 500;
          done->body = {{"ok", false}, {"error", "background job failed"}};
        }
      },
      [resp, next, done, after = std::move(after)](uvcpp::uvcpp_work* w, int status) {
        if (status != 0) {
          done->status = 500;
          done->body = {{"ok", false},
                        {"error", "background work failed: " + uv_error_string(status)}};
        }
        if (after) after(*done);
        std::string text = done->body.dump();
        resp->status(done->status).set_header("cache-control", "no-store").json_str(std::move(text));
        resp->end();
        next();
        delete done;
        delete w;
      });
  if (rc != 0) {
    delete req;
    delete done;
    send_error(*resp, 503, "could not queue background work", "work_queue_full");
    return false;
  }
  return true;
}

void Application::add_history(const Principal& principal, const std::string& kind,
                              const std::string& summary, const nlohmann::json& result) {
  HistoryItem item;
  item.user_id = principal.user.id;
  item.kind = kind;
  item.summary = summary;
  item.status = result.value("ok", false) ? "success" : "error";
  item.http_status = result.value("status", 0);
  if (result.contains("timing") && result["timing"].is_object()) {
    item.latency_ms = result["timing"].value("totalMs", 0LL);
  }
  item.size_bytes = result.value("bodySize", 0LL);
  nlohmann::json detail = {{"request", result.value("request", nlohmann::json::object())},
                           {"status", item.http_status},
                           {"error", result.value("error", std::string())},
                           {"timing", result.value("timing", nlohmann::json::object())}};
  if (kind == "tcp" || kind == "udp") {
    detail["sent"] = result.value("sent", nlohmann::json::object());
    detail["received"] = result.value("received", nlohmann::json::object());
  }
  if (kind == "tls") {
    detail["subject"] = result.value("subject", std::string());
    detail["issuer"] = result.value("issuer", std::string());
    detail["daysRemaining"] = result.value("daysRemaining", 0);
  }
  item.detail = detail.dump();
  store_.add_history(std::move(item));
}

// ---------------------------------------------------------------------------
// Self-check
// ---------------------------------------------------------------------------
int Application::self_check() {
  uvcpp::uvcpp_set_threadpool_size(0);
  int failures = 0;
  auto check = [&failures](bool ok, const char* name) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) ++failures;
  };
  std::printf("uvscope %s self-check\n", UVSCOPE_VERSION);
  check(uvcpp::version_string() != nullptr, "libuvcpp reports a version");

  const std::string hash = password_hash("correct horse battery staple");
  check(!hash.empty(), "password hash created");
  check(password_verify("correct horse battery staple", hash), "password verifies");
  check(!password_verify("wrong password", hash), "wrong password rejected");

  // Address groups and routing rules. Offline: the mainland list is embedded at
  // build time, so this also proves the generated data reached the binary.
  {
    std::string routing_error;
    IpAddress ip;
    check(parse_ip_address("127.0.0.1", &ip, &routing_error) && ip.valid && !ip.v6,
          "IP literal parsing normalises IPv4");
    check(parse_ip_address("::ffff:1.2.3.4", &ip, &routing_error) && !ip.v6,
          "IPv4-mapped IPv6 normalises to IPv4");
    IpRange subnet;
    check(parse_cidr_range("192.168.5.0/24", &subnet, &routing_error),
          "CIDR parses");
    IpAddress inside;
    IpAddress outside;
    parse_ip_address("192.168.5.7", &inside, nullptr);
    parse_ip_address("192.168.6.1", &outside, nullptr);
    check(ip_in_range(subnet, inside) && !ip_in_range(subnet, outside),
          "CIDR containment is exact");

    AddressGroup lan;
    routing_error.clear();
    check(custom_group_from_json(
              {{"name", "lan"}, {"cidrs", {"10.0.0.0/8", "10.1.0.0/16"}}},
              &lan, &routing_error),
          "custom address group parses");
    lan.id = "lan";

    std::vector<AddressGroup> all = builtin_address_groups();
    all.push_back(lan);
    auto find_group = [&all](const char* id) -> const AddressGroup* {
      for (const auto& group : all) {
        if (group.id == id) return &group;
      }
      return nullptr;
    };

    IpAddress loopback_ip;
    IpAddress cn_ip;
    IpAddress public_ip;
    IpAddress private_ip;
    parse_ip_address("127.0.0.1", &loopback_ip, nullptr);
    parse_ip_address("1.0.1.1", &cn_ip, nullptr);
    parse_ip_address("8.8.8.8", &public_ip, nullptr);
    parse_ip_address("10.0.0.1", &private_ip, nullptr);

    const AddressGroup* loopback = find_group("loopback");
    check(loopback != nullptr && group_contains(all, *loopback, loopback_ip),
          "loopback group contains 127.0.0.1");
    const AddressGroup* mainland = find_group("mainland");
    check(mainland != nullptr && !mainland->ranges.empty() &&
              group_contains(all, *mainland, cn_ip),
          "embedded mainland ranges load and match 1.0.1.1");
    const AddressGroup* overseas = find_group("overseas");
    check(overseas != nullptr && group_contains(all, *overseas, public_ip),
          "public address outside the mainland is overseas");
    check(overseas != nullptr && !group_contains(all, *overseas, private_ip),
          "private address is not overseas");
    check(overseas != nullptr && !group_contains(all, *overseas, cn_ip),
          "mainland address is not overseas");
    const AddressGroup* custom = find_group("lan");
    check(custom != nullptr && group_contains(all, *custom, private_ip),
          "custom group matches its CIDR");

    nlohmann::json rules = nlohmann::json::array();
    rules.push_back({{"groupId", "lan"},
                     {"action", "proxy"},
                     {"proxy",
                      {{"protocol", "socks5"}, {"host", "127.0.0.1"}, {"port", 1080}}}});
    const nlohmann::json routing_input = {{"rules", rules},
                                          {"default", {{"action", "direct"}}}};
    RoutingConfig config;
    routing_error.clear();
    check(routing_config_from_json(routing_input, all, &config, &routing_error),
          "routing rules parse against the available groups");
    const auto lan_decision = route_decide(config, all, private_ip);
    check(lan_decision.matched && lan_decision.action == "proxy" &&
              lan_decision.groupId == "lan",
          "a rule routes its group to the proxy");
    const auto fallback = route_decide(config, all, public_ip);
    check(!fallback.matched && fallback.action == "direct",
          "unmatched addresses use the default action");

    RoutingConfig rejected;
    nlohmann::json unknown = {{"rules", nlohmann::json::array()}};
    unknown["rules"].push_back({{"groupId", "does-not-exist"}, {"action", "direct"}});
    routing_error.clear();
    check(!routing_config_from_json(unknown, all, &rejected, &routing_error),
          "a rule with an unknown group is rejected");
  }

  // Listener config JSON round-trip and validation of the new fields.
  {
    ListenerConfig cfg;
    cfg.id = make_id();
    cfg.transport = "tcp";
    cfg.name = "roundtrip";
    cfg.host = "127.0.0.1";
    cfg.port = 19000;
    cfg.forward_host = "127.0.0.1";
    cfg.forward_port = 19001;
    cfg.sniff = true;
    cfg.cert_id = std::string(24, 'a');
    cfg.has_custom_cert = false;
    cfg.cache_limit_bytes = 65536;
    const auto encoded = listener_config_to_json(cfg);
    ListenerConfig decoded;
    std::string cfg_error;
    check(listener_config_from_json(encoded, &decoded, &cfg_error) &&
              decoded.forward_host == "127.0.0.1" && decoded.forward_port == 19001 &&
              decoded.sniff && decoded.cert_id == cfg.cert_id &&
              decoded.cache_limit_bytes == 65536 && !decoded.intercept.empty() == false,
          "listener config JSON round-trips the new forwarding fields");
    ListenerConfig bad = cfg;
    bad.cache_limit_bytes = 1024;
    cfg_error.clear();
    check(!validate_listener_config(bad, &cfg_error),
          "listener config rejects cacheLimitBytes below the 64 KiB floor");
    bad = cfg;
    bad.forward_port = bad.port;
    bad.forward_host = bad.host;
    cfg_error.clear();
    check(!validate_listener_config(bad, &cfg_error),
          "listener config rejects a self-loop forward target");
    bad = cfg;
    bad.transport = "udp";
    bad.intercept = "https";
    cfg_error.clear();
    check(!validate_listener_config(bad, &cfg_error),
          "listener config rejects UDP interception");
    bad = cfg;
    bad.cert_pem = "pem";
    bad.key_pem = "key";
    cfg_error.clear();
    check(!validate_listener_config(bad, &cfg_error),
          "listener config rejects certId combined with custom PEM");
    bad = cfg;
    bad.cert_id.clear();
    bad.intercept = "https";
    bad.forward_host.clear();
    bad.forward_port = 0;
    cfg_error.clear();
    check(!validate_listener_config(bad, &cfg_error) &&
              cfg_error == "intercept requires an upstream forward target",
          "listener config requires an upstream target for interception");
    bad = cfg;
    bad.cert_id.clear();
    bad.intercept = "https";
    cfg_error.clear();
    check(validate_listener_config(bad, &cfg_error),
          "listener config accepts https interception with an upstream target");
    bad.intercept = "mysql-tls";
    cfg_error.clear();
    check(validate_listener_config(bad, &cfg_error),
          "listener config accepts mysql-tls interception with an upstream target");
  }

  // MySQL protocol framing, handshake recognition and conversation parsing.
  {
    auto packet_bytes = [](std::uint8_t seq, const std::string& payload) {
      std::string out;
      const std::uint32_t len = static_cast<std::uint32_t>(payload.size());
      out.push_back(static_cast<char>(len & 0xFF));
      out.push_back(static_cast<char>((len >> 8) & 0xFF));
      out.push_back(static_cast<char>((len >> 16) & 0xFF));
      out.push_back(static_cast<char>(seq));
      out += payload;
      return out;
    };
    auto lenenc_str = [](const std::string& s) {
      std::string out;
      out.push_back(static_cast<char>(s.size()));
      out += s;
      return out;
    };
    auto handshake_response = [](std::uint32_t caps, std::size_t size) {
      std::string out(size, '\0');
      out[0] = static_cast<char>(caps & 0xFF);
      out[1] = static_cast<char>((caps >> 8) & 0xFF);
      out[2] = static_cast<char>((caps >> 16) & 0xFF);
      out[3] = static_cast<char>((caps >> 24) & 0xFF);
      return out;
    };

    // Framer: split reads, coalesced packets and oversize rejection.
    {
      MysqlFramer framer;
      const std::string one = packet_bytes(0, "hello");
      const std::string two = packet_bytes(1, "world!");
      framer.feed(one.data(), 2);
      check(framer.take_packets().empty(), "mysql framer waits for a full header");
      framer.feed(one.data() + 2, one.size() - 2);
      auto packets = framer.take_packets();
      check(packets.size() == 1 && packets[0].seq == 0 &&
                packets[0].payload == "hello",
            "mysql framer handles a fragmented packet");
      std::string combined = one + two;
      framer.feed(combined.data(), combined.size());
      packets = framer.take_packets();
      check(packets.size() == 2 && packets[0].payload == "hello" &&
                packets[1].seq == 1 && packets[1].payload == "world!",
            "mysql framer splits coalesced packets");

      MysqlFramer limited(16);
      std::string oversized;
      oversized.push_back(17);
      oversized.push_back(0);
      oversized.push_back(0);
      oversized.push_back(0);
      oversized.append(17, 'x');
      limited.feed(oversized.data(), oversized.size());
      check(limited.failed() && limited.take_packets().empty(),
            "mysql framer rejects a packet above its payload limit");

      std::string raw = one + std::string("\x16\x03\x01tlshello", 11);
      MysqlPacket extracted;
      std::string raw_packet;
      const auto status = extract_mysql_packet(&raw, &extracted, &raw_packet);
      check(status == MysqlExtractStatus::Packet && raw_packet == one &&
                raw == std::string("\x16\x03\x01tlshello", 11) &&
                extracted.seq == 0 && extracted.payload == "hello",
            "mysql extract leaves trailing TLS bytes untouched");
    }

    // Greeting and SSLRequest recognition.
    {
      std::string greeting;
      greeting.push_back(0x0a);
      greeting += "8.0.36";
      greeting.push_back('\0');
      greeting.append("\x07\x00\x00\x00", 4);  // thread id 7
      greeting.append("12345678", 8);
      greeting.push_back('\0');
      greeting.append("\x00\x0a", 2);  // flags low: PROTOCOL_41 | SSL
      greeting.push_back(0x21);
      greeting.append("\x02\x00", 2);  // status flags
      greeting.append("\x08\x00", 2);  // flags high: PLUGIN_AUTH
      greeting.push_back(0x15);        // auth plugin data length
      greeting.append(10, '\0');
      greeting.append("abcdefghijkl", 12);
      greeting.push_back('\0');
      greeting += "mysql_native_password";
      greeting.push_back('\0');
      check(looks_like_mysql_greeting(greeting) && !looks_like_mysql_greeting("x"),
            "mysql greeting detection checks protocol 10");
      MysqlGreeting parsed;
      check(parse_greeting(greeting, &parsed) && parsed.server_version == "8.0.36" &&
                parsed.thread_id == 7 && parsed.client_ssl &&
                (parsed.capability_flags & kMysqlClientPluginAuth) != 0 &&
                parsed.auth_plugin_name == "mysql_native_password",
            "mysql greeting fields parse");

      const std::string ssl = handshake_response(kMysqlClientSsl | 0x00000200, 32);
      check(is_ssl_request(ssl), "mysql SSLRequest recognised");
      check(!is_ssl_request(ssl.substr(0, 31)) &&
                !is_ssl_request(handshake_response(0x00000200, 32)),
            "mysql SSLRequest requires 32 bytes and CLIENT_SSL");
      const std::string response = handshake_response(0x00000200, 32);
      check(looks_like_handshake_response(response) && !looks_like_handshake_response(ssl) &&
                !looks_like_handshake_response("short"),
            "mysql handshake response recognition excludes SSLRequest");
    }

    // Conversation parser: auth produces no capture; SQL commands do.
    {
      MysqlConversationParser parser;
      MysqlPacket pkt;
      pkt.seq = 0;
      pkt.payload = std::string(1, '\x0a') + "8.0.0\0";
      parser.on_server_packet(pkt);
      pkt.seq = 1;
      pkt.payload = handshake_response(kMysqlClientSsl | 0x00000200, 32);
      parser.on_client_packet(pkt);  // SSLRequest
      pkt.seq = 2;
      pkt.payload = handshake_response(0x00000200, 32);
      parser.on_client_packet(pkt);  // HandshakeResponse41
      pkt.seq = 3;
      pkt.payload = std::string("\x00\x00\x00\x02\x00\x00\x00", 7);
      parser.on_server_packet(pkt);  // auth OK
      check(parser.take_results().empty(), "mysql auth phase produces no captures");

      // COM_QUERY + result set with one column and one row.
      pkt.seq = 0;
      pkt.payload = std::string(1, '\x03') + "SELECT 1";
      parser.on_client_packet(pkt);
      pkt.seq = 1;
      pkt.payload = std::string(1, '\x01');
      parser.on_server_packet(pkt);
      pkt.seq = 2;
      pkt.payload = lenenc_str("def") + lenenc_str("db") + lenenc_str("t") +
                    lenenc_str("t") + lenenc_str("1") + lenenc_str("1");
      parser.on_server_packet(pkt);
      pkt.seq = 3;
      pkt.payload = std::string("\xfe\x00\x00\x02\x00", 5);
      parser.on_server_packet(pkt);  // EOF after columns
      pkt.seq = 4;
      pkt.payload = std::string("\x01" "1", 2);
      parser.on_server_packet(pkt);  // row
      pkt.seq = 5;
      pkt.payload = std::string("\xfe\x00\x00\x02\x00", 5);
      parser.on_server_packet(pkt);  // EOF after rows
      auto results = parser.take_results();
      check(results.size() == 1 && results[0].ok && results[0].sql == "SELECT 1" &&
                results[0].command == "query" && results[0].row_count == 1 &&
                results[0].column_count == 1 && results[0].columns.size() == 1 &&
                results[0].columns[0] == "1" && results[0].request_bytes > 0 &&
                results[0].response_bytes > 0,
            "mysql COM_QUERY result set parses");

      // COM_QUERY with multi-column/multi-row result set.
      pkt.payload = std::string(1, '\x03') + "SELECT a, b FROM t";
      parser.on_client_packet(pkt);
      pkt.payload = std::string(1, '\x02');
      parser.on_server_packet(pkt);
      pkt.payload = lenenc_str("def") + lenenc_str("db") + lenenc_str("t") +
                    lenenc_str("t") + lenenc_str("a") + lenenc_str("a");
      parser.on_server_packet(pkt);
      pkt.payload = lenenc_str("def") + lenenc_str("db") + lenenc_str("t") +
                    lenenc_str("t") + lenenc_str("b") + lenenc_str("b");
      parser.on_server_packet(pkt);
      pkt.payload = std::string("\xfe\x00\x00\x02\x00", 5);
      parser.on_server_packet(pkt);
      pkt.payload = std::string("\x01" "1" "\x01" "2", 4);
      parser.on_server_packet(pkt);
      pkt.payload = std::string("\x01" "3" "\x01" "4", 4);
      parser.on_server_packet(pkt);
      pkt.payload = std::string("\xfe\x00\x00\x02\x00", 5);
      parser.on_server_packet(pkt);
      results = parser.take_results();
      check(results.size() == 1 && results[0].row_count == 2 &&
                results[0].column_count == 2 && results[0].columns.size() == 2 &&
                results[0].columns[0] == "a" && results[0].columns[1] == "b",
            "mysql multi-column result set parses");

      // COM_QUERY OK response with affected rows / last insert id / warnings.
      pkt.payload = std::string(1, '\x03') + "INSERT INTO t VALUES (1)";
      parser.on_client_packet(pkt);
      pkt.payload = std::string("\x00\x02\x05\x02\x00\x01\x00", 7);
      parser.on_server_packet(pkt);
      results = parser.take_results();
      check(results.size() == 1 && results[0].ok && results[0].has_ok_fields &&
                results[0].affected_rows == 2 && results[0].last_insert_id == 5 &&
                results[0].warnings == 1,
            "mysql OK packet fields parse");

      // COM_QUERY ERR response.
      pkt.payload = std::string(1, '\x03') + "SELECT bad";
      parser.on_client_packet(pkt);
      pkt.payload = std::string("\xff\x28\x04#42000syntax error", 21);
      parser.on_server_packet(pkt);
      results = parser.take_results();
      check(results.size() == 1 && !results[0].ok && results[0].error_code == 1064 &&
                results[0].error_message == "syntax error",
            "mysql ERR packet fields parse");

      // COM_INIT_DB and COM_STMT_PREPARE.
      pkt.payload = std::string(1, '\x02') + "mydb";
      parser.on_client_packet(pkt);
      pkt.payload = std::string("\x00\x00\x00\x02\x00\x00\x00", 7);
      parser.on_server_packet(pkt);
      pkt.payload = std::string(1, '\x16') + "SELECT ?";
      parser.on_client_packet(pkt);
      pkt.payload = std::string("\x00\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00", 12);
      parser.on_server_packet(pkt);
      results = parser.take_results();
      check(results.size() == 2 && results[0].command == "init_db" &&
                results[0].database == "mydb" && results[0].ok &&
                results[1].command == "prepare" && results[1].sql == "SELECT ?",
            "mysql COM_INIT_DB and COM_STMT_PREPARE parse");

      // Other commands and malformed packets do not break later queries.
      pkt.payload = std::string(1, '\x0e');  // COM_PING
      parser.on_client_packet(pkt);
      pkt.payload = std::string("\x00\x00\x00\x02\x00\x00\x00", 7);
      parser.on_server_packet(pkt);
      check(parser.take_results().empty(), "mysql non-SQL commands produce no captures");
      pkt.payload = std::string("\xff\x01", 2);  // malformed ERR
      parser.on_client_packet(pkt);
      pkt.payload = std::string("\xff", 1);
      parser.on_server_packet(pkt);
      parser.take_results();
      pkt.payload = std::string(1, '\x03') + "SELECT 2";
      parser.on_client_packet(pkt);
      pkt.payload = std::string("\x00\x00\x00\x02\x00\x00\x00", 7);
      parser.on_server_packet(pkt);
      results = parser.take_results();
      check(results.size() == 1 && results[0].sql == "SELECT 2",
            "mysql malformed traffic does not break later queries");

      // Draft building and CaptureStore add_mysql.
      CaptureStore store(8192);
      CaptureDraft draft = build_mysql_capture_draft(results[0], "session-1", "mysql-tls");
      check(draft.summary == "SELECT 2" && draft.fields.value("command", "") == "query" &&
                draft.fields.value("ok", false) && draft.category == "mysql-tls",
            "mysql capture draft fields are populated");
      check(store.add_mysql(draft), "capture store accepts a mysql capture");
      auto listed = store.list("mysql-tls", "", 10, 0);
      check(store.count() == 1 && listed.value("total", 0) == 1 &&
                listed["captures"][0].value("sql", "") == "SELECT 2" &&
                listed["captures"][0].contains("errorCode") &&
                listed["captures"][0].contains("rowCount") &&
                listed["categories"].value("mysql-tls", 0) == 1,
            "capture store mysql list fields are present");
      nlohmann::json detail;
      const std::string cid = listed["captures"][0].value("id", "");
      check(store.get(cid, &detail) && detail.value("sql", "") == "SELECT 2" &&
                detail.value("durationMs", -1) >= 0 &&
                detail.contains("requestBytes") && detail.contains("responseBytes"),
            "capture store mysql detail includes all fields");
      check(CaptureStore::to_text(detail).find("sql: SELECT 2") != std::string::npos,
            "capture store mysql text export includes the SQL");
    }

    // COM_QUERY with CLIENT_QUERY_ATTRIBUTES (MySQL 8 client format).
    {
      auto authenticate = [&](MysqlConversationParser* parser, std::uint32_t caps) {
        MysqlPacket p;
        p.seq = 0;
        p.payload = std::string(1, '\x0a') + "8.0.46\0";
        parser->on_server_packet(p);
        p.seq = 1;
        p.payload = handshake_response(caps, 32);
        parser->on_client_packet(p);  // HandshakeResponse41
        p.seq = 2;
        p.payload = std::string("\x00\x00\x00\x02\x00\x00\x00", 7);
        parser->on_server_packet(p);  // auth OK
      };
      auto send_ok_query = [&](MysqlConversationParser* parser,
                               const std::string& payload, MysqlResult* out) {
        MysqlPacket p;
        p.seq = 0;
        p.payload = payload;
        parser->on_client_packet(p);
        p.seq = 1;
        p.payload = std::string("\x00\x00\x00\x02\x00\x00\x00", 7);
        parser->on_server_packet(p);
        auto results = parser->take_results();
        if (results.size() == 1) *out = results[0];
        return results.size() == 1;
      };

      // Real MySQL 8 client bytes: parameter_count=0, parameter_set_count=1.
      MysqlConversationParser attributes_parser;
      authenticate(&attributes_parser, kMysqlClientQueryAttributes | 0x00000200);
      MysqlResult result;
      check(send_ok_query(&attributes_parser,
                          std::string("\x03\x00\x01SELECT 1 AS one", 18),
                          &result) &&
                result.sql == "SELECT 1 AS one" && result.command == "query" &&
                result.ok && result.request_bytes == 22,
            "mysql COM_QUERY strips CLIENT_QUERY_ATTRIBUTES prefix");
      CaptureDraft query_draft =
          build_mysql_capture_draft(result, "session-2", "mysql-tls");
      check(query_draft.summary == "SELECT 1 AS one",
            "mysql query-attributes capture summary drops prefix");

      // parameter_count=1 with a VAR_STRING attribute value.
      MysqlConversationParser attribute_arg_parser;
      authenticate(&attribute_arg_parser,
                   kMysqlClientQueryAttributes | 0x00000200);
      std::string with_param;
      with_param.push_back('\x03');  // COM_QUERY
      with_param.push_back('\x01');  // parameter_count = 1
      with_param.push_back('\x01');  // parameter_set_count = 1
      with_param.push_back('\x00');  // null bitmap
      with_param.push_back('\x01');  // new_params_bind_flag
      with_param.push_back('\xfe');  // MYSQL_TYPE_STRING
      with_param.push_back('\x00');  // type flags
      with_param.append("\x01" "a", 2);  // parameter name "a"
      with_param.append("\x01" "x", 2);  // value "x"
      with_param += "SELECT 2";
      MysqlResult arg_result;
      check(send_ok_query(&attribute_arg_parser, with_param, &arg_result) &&
                arg_result.sql == "SELECT 2" && arg_result.ok,
            "mysql COM_QUERY skips query attribute values");

      // Without the capability the old body format is unchanged.
      MysqlConversationParser plain_parser;
      authenticate(&plain_parser, 0x00000200);
      MysqlResult plain_result;
      check(send_ok_query(&plain_parser, std::string("\x03SELECT 3", 9),
                          &plain_result) &&
                plain_result.sql == "SELECT 3",
            "mysql COM_QUERY without query attributes stays unchanged");

      // Truncated attribute header drops the capture and keeps the connection.
      MysqlConversationParser malformed_parser;
      authenticate(&malformed_parser, kMysqlClientQueryAttributes | 0x00000200);
      MysqlPacket malformed_packet;
      malformed_packet.payload = std::string("\x03\x00", 2);
      malformed_parser.on_client_packet(malformed_packet);
      malformed_packet.payload = std::string("\x00\x00\x00\x02\x00\x00\x00", 7);
      malformed_parser.on_server_packet(malformed_packet);
      check(malformed_parser.take_results().empty(),
            "mysql malformed query attributes drop the capture");
      MysqlResult next_result;
      check(send_ok_query(&malformed_parser,
                          std::string("\x03\x00\x01SELECT 4", 11),
                          &next_result) &&
                next_result.sql == "SELECT 4",
            "mysql malformed query attributes keep later commands parseable");
    }
  }

  // Capture store invariants: FIFO byte-limit eviction and single-entry
  // truncation inside the byte budget.
  {
    nlohmann::json payload = binary_json(std::string("\x00\xff" "A", 3), kTrafficSampleBytes);
    check(payload.value("length", 0) == 3 && payload.value("truncated", true) == false &&
              payload.value("encoding", std::string()) == "base64" &&
              payload.contains("hex") && payload.contains("base64") &&
              !payload.contains("text"),
          "binary payload JSON is binary-safe");
    CaptureStore ring(400);
    nlohmann::json first = {{"category", "plain-http"},
                            {"summary", "GET http://example.com/one"},
                            {"url", "http://example.com/one"},
                            {"bytes", 10}};
    check(ring.add(first), "capture store accepts first entry");
    const std::string first_id = first.value("id", std::string());
    nlohmann::json second = {{"category", "plain-http"},
                             {"summary", "GET http://example.com/two"},
                             {"url", "http://example.com/two"},
                             {"bytes", 10}};
    nlohmann::json third = {{"category", "plain-mysql"},
                            {"summary", "SELECT 1"},
                            {"sql", "SELECT 1"},
                            {"bytes", 10}};
    check(ring.add(second), "capture store accepts second entry");
    check(ring.add(third), "capture store accepts third entry");
    check(ring.bytes() <= ring.limit_bytes(), "capture store byte total stays within limit");
    nlohmann::json ignored;
    check(!ring.get(first_id, &ignored), "capture store evicts the oldest entry first");
    const std::string third_id = third.value("id", std::string());
    check(ring.get(third_id, &ignored) && ring.list("", "", 100, 0).value("total", 0) >= 1,
          "capture store keeps the newest entry");

    CaptureStore bounded(kCaptureMinLimitBytes);
    CaptureDraft draft;
    draft.session_id = "selfcheck-session";
    draft.summary = "POST http://example.com/big";
    draft.fields = {{"method", "POST"}, {"scheme", "http"},
                    {"host", "example.com"}, {"url", "http://example.com/big"},
                    {"path", "/big"}, {"requestHeaders", nlohmann::json::array()},
                    {"status", 200}, {"responseHeaders", nlohmann::json::array()},
                    {"contentType", "text/plain"}, {"requestBytes", 5},
                    {"responseBytes", 20000}, {"bytes", 20005},
                    {"startedAt", now_iso8601()}, {"durationMs", 1}};
    draft.request_body = "hello";
    draft.response_body = std::string(20000, 'A');
    check(bounded.add_http(draft), "large capture is trimmed into the byte limit");
    nlohmann::json detail;
    check(bounded.bytes() <= bounded.limit_bytes() && bounded.count() == 1 &&
              bounded.bytes() == bounded.list("", "", 100, 0).value("totalBytes", 0),
            "trimmed capture keeps the hard byte invariant");
    const auto queried = bounded.list("plain-http", "example.com", 100, 0);
    check(queried.value("total", 0) == 1 && queried.value("totalBytes", 0) <= bounded.limit_bytes() &&
              queried["categories"].value("https", -1) == 0 &&
              queried["categories"].value("mysql-tls", -1) == 0 &&
              queried["categories"].value("plain-mysql", -1) == 0,
          "capture query filters, searches and reports fixed categories");
    if (queried["captures"].is_array() && !queried["captures"].empty()) {
      const std::string cap_id = queried["captures"][0].value("id", std::string());
      check(bounded.get(cap_id, &detail) && detail.value("truncated", false) &&
                detail.contains("responseBody") &&
                detail["responseBody"].value("truncated", false),
            "trimmed capture is marked truncated and retains body metadata");
    }
  }

  // HTTP/1.1 incremental parser: fragmentation, chunked encoding, keep-alive
  // pipelining and binary bodies.
  {
    Http1Parser parser(true);
    const std::string request =
        "POST /submit?x=1 HTTP/1.1\r\nHost: example.com\r\nContent-Length: 5\r\n\r\nhello";
    for (char c : request) parser.feed(&c, 1);
    auto messages = parser.take_messages();
    check(!parser.failed() && messages.size() == 1 &&
              messages[0].method == "POST" && messages[0].target == "/submit?x=1" &&
              messages[0].body == "hello" && messages[0].body_length == 5,
          "HTTP parser handles a byte-fragmented header and body");

    Http1Parser chunked(true);
    const std::string chunk_request =
        "POST /chunk HTTP/1.1\r\nHost: example.com\r\nTransfer-Encoding: chunked\r\n\r\n"
        "4\r\nWiki\r\n5\r\npedia\r\n0\r\n\r\n";
    for (std::size_t i = 0; i < chunk_request.size(); i += 7) {
      chunked.feed(chunk_request.data() + i, std::min<std::size_t>(7, chunk_request.size() - i));
    }
    auto chunk_messages = chunked.take_messages();
    check(!chunked.failed() && chunk_messages.size() == 1 &&
              chunk_messages[0].body == "Wikipedia",
          "HTTP parser decodes chunked transfer encoding across reads");

    Http1Parser pipeline(true);
    const std::string two = "GET /one HTTP/1.1\r\nHost: a\r\n\r\nGET /two HTTP/1.1\r\nHost: a\r\n\r\n";
    pipeline.feed(two.data(), two.size());
    auto pipelined = pipeline.take_messages();
    check(pipelined.size() == 2 && pipelined[0].target == "/one" &&
              pipelined[1].target == "/two",
          "HTTP parser handles two keep-alive requests in one read");

    Http1Parser binary(true);
    const std::string bin_head = "POST /bin HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\n\r\n";
    const std::string bin_body("\0\xff\nA", 4);
    binary.feed(bin_head.data(), bin_head.size());
    binary.feed(bin_body.data(), bin_body.size());
    auto bin_messages = binary.take_messages();
    check(bin_messages.size() == 1 && bin_messages[0].body == bin_body &&
              bin_messages[0].body_length == 4,
          "HTTP parser preserves binary bodies");

    Http1Parser response(false);
    const std::string resp =
        "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2\r\n\r\nok";
    response.feed(resp.data(), resp.size());
    auto resp_messages = response.take_messages();
    check(resp_messages.size() == 1 && resp_messages[0].status == 200 &&
              resp_messages[0].body == "ok",
          "HTTP response parser handles Content-Length");

    Http1Parser bad(true);
    const std::string garbage("\x00\x01\x02not-http\r\n\r\n", 17);
    bad.feed(garbage.data(), garbage.size());
    check(bad.failed(), "malformed HTTP is rejected without throwing");
  }

  // TLS ClientHello sniffing from static byte vectors, including TCP and
  // multi-record fragmentation.
  {
    static const unsigned char kHello[] = {
        0x16, 0x03, 0x01, 0x00, 0x62, 0x01, 0x00, 0x00, 0x5e, 0x03, 0x03, 0x00,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c,
        0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
        0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x00, 0x00, 0x06, 0x13, 0x01,
        0x13, 0x02, 0xc0, 0x2f, 0x01, 0x00, 0x00, 0x2f, 0x00, 0x00, 0x00, 0x10,
        0x00, 0x0e, 0x00, 0x00, 0x0b, 0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65,
        0x2e, 0x63, 0x6f, 0x6d, 0x00, 0x10, 0x00, 0x0e, 0x00, 0x0c, 0x02, 0x68,
        0x32, 0x08, 0x68, 0x74, 0x74, 0x70, 0x2f, 0x31, 0x2e, 0x31, 0x00, 0x2b,
        0x00, 0x05, 0x04, 0x03, 0x04, 0x03, 0x03};
    TlsClientHelloParser fragmented;
    for (std::size_t i = 0; i < sizeof(kHello); i += 5) {
      fragmented.feed(reinterpret_cast<const char*>(kHello + i),
                      std::min<std::size_t>(5, sizeof(kHello) - i));
    }
    const auto& hello = fragmented.result();
    check(fragmented.status() == TlsClientHelloParser::Status::Parsed &&
              hello.sni == "example.com" && hello.alpn.size() == 2 &&
              hello.alpn[0] == "h2" && hello.alpn[1] == "http/1.1" &&
              hello.version == "TLSv1.3",
          "TLS ClientHello parser extracts SNI, ALPN and supported version from fragments");

    static const unsigned char kSplitA[] = {
        0x16, 0x03, 0x01, 0x00, 0x0a, 0x01, 0x00, 0x00, 0x5e, 0x03, 0x03, 0x00,
        0x01, 0x02, 0x03};
    static const unsigned char kSplitB[] = {
        0x16, 0x03, 0x01, 0x00, 0x58, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a,
        0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16,
        0x17, 0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x00, 0x00, 0x06,
        0x13, 0x01, 0x13, 0x02, 0xc0, 0x2f, 0x01, 0x00, 0x00, 0x2f, 0x00, 0x00,
        0x00, 0x10, 0x00, 0x0e, 0x00, 0x00, 0x0b, 0x65, 0x78, 0x61, 0x6d, 0x70,
        0x6c, 0x65, 0x2e, 0x63, 0x6f, 0x6d, 0x00, 0x10, 0x00, 0x0e, 0x00, 0x0c,
        0x02, 0x68, 0x32, 0x08, 0x68, 0x74, 0x74, 0x70, 0x2f, 0x31, 0x2e, 0x31,
        0x00, 0x2b, 0x00, 0x05, 0x04, 0x03, 0x04, 0x03, 0x03};
    TlsClientHelloParser records;
    records.feed(reinterpret_cast<const char*>(kSplitA), sizeof(kSplitA));
    records.feed(reinterpret_cast<const char*>(kSplitB), sizeof(kSplitB));
    check(records.status() == TlsClientHelloParser::Status::Parsed &&
              records.result().sni == "example.com",
          "TLS ClientHello parser reassembles multiple TLS handshake records");

    TlsClientHelloParser not_tls;
    const std::string http("GET / HTTP/1.1\r\n\r\n");
    not_tls.feed(http.data(), http.size());
    check(not_tls.status() == TlsClientHelloParser::Status::NotTls,
          "TLS parser rejects plaintext HTTP as non-TLS");

    TlsClientHelloParser malformed;
    static const unsigned char kBad[] = {0x16, 0x03, 0x01, 0x7f, 0xff, 0x01};
    malformed.feed(reinterpret_cast<const char*>(kBad), sizeof(kBad));
    malformed.finish();
    check(malformed.status() == TlsClientHelloParser::Status::Failed,
          "malformed TLS ClientHello fails safely");
  }

  // Forwarding sniff helpers: prefix classification, FIFO HTTP exchange pairs
  // and capture draft/export formatting.
  {
    check(classify_forward_prefix("") == ForwardProtocol::NeedMore &&
              classify_forward_prefix(std::string("\x16\x03\x01", 3)) ==
                  ForwardProtocol::Tls &&
              classify_forward_prefix("GET ") == ForwardProtocol::Http &&
              classify_forward_prefix("GE") == ForwardProtocol::NeedMore &&
              classify_forward_prefix(std::string("\x00\x01", 2)) ==
                  ForwardProtocol::Other,
          "forward prefix classifier separates TLS, HTTP and binary streams");
    Http1ExchangeTracker tracker;
    Http1Parser req_parser(true);
    Http1Parser resp_parser(false);
    const std::string req1 = "GET /ok HTTP/1.1\r\nHost: example.com\r\n\r\n";
    const std::string req2 = "POST /data HTTP/1.1\r\nHost: example.com:8080\r\n"
                             "Content-Length: 5\r\n\r\nhello";
    req_parser.feed(req1.data(), req1.size());
    req_parser.feed(req2.data(), req2.size());
    for (auto& message : req_parser.take_messages()) {
      tracker.on_request(std::move(message), 1000, "2026-01-01T00:00:00Z");
    }
    const std::string resp1 = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
                              "Content-Length: 2\r\n\r\nok";
    const std::string resp2 = "HTTP/1.1 201 Created\r\nContent-Type: application/octet-stream\r\n"
                              "Content-Length: 5\r\n\r\nworld";
    resp_parser.feed(resp1.data(), resp1.size());
    resp_parser.feed(resp2.data(), resp2.size());
    for (auto& message : resp_parser.take_messages()) {
      tracker.on_response(std::move(message), 1042);
    }
    auto exchanges = tracker.take_exchanges();
    check(exchanges.size() == 2 && tracker.pending_requests() == 0 &&
              exchanges[0].request.target == "/ok" && exchanges[0].response.status == 200 &&
              exchanges[1].request.target == "/data" && exchanges[1].response.status == 201 &&
              exchanges[1].duration_ms == 42,
          "HTTP exchange tracker pairs pipelined keep-alive responses in FIFO order");
    if (exchanges.size() == 2) {
      const auto first_draft = build_http_capture_draft(
          exchanges[0].request, exchanges[0].response, "sess-1", "127.0.0.1",
          exchanges[0].started_ms, exchanges[0].duration_ms, exchanges[0].started_at);
      check(first_draft.category == "plain-http" &&
                first_draft.summary == "GET http://example.com/ok" &&
                first_draft.fields.value("url", std::string()) ==
                    "http://example.com/ok" &&
                first_draft.fields.value("path", std::string()) == "/ok" &&
                first_draft.fields.value("status", 0) == 200 &&
                first_draft.fields.value("contentType", std::string()) == "text/plain" &&
                first_draft.response_body == "ok",
            "HTTP capture draft carries request/response fields and body");
      const auto second_draft = build_http_capture_draft(
          exchanges[1].request, exchanges[1].response, "sess-1", "127.0.0.1",
          exchanges[1].started_ms, exchanges[1].duration_ms, exchanges[1].started_at);
      check(second_draft.fields.value("host", std::string()) == "example.com:8080" &&
                second_draft.summary == "POST http://example.com:8080/data" &&
                second_draft.request_body == "hello",
            "HTTP capture draft keeps the request Host header including its port");
      const auto https_draft = build_http_capture_draft(
          exchanges[0].request, exchanges[0].response, "sess-1", "127.0.0.1",
          exchanges[0].started_ms, exchanges[0].duration_ms, exchanges[0].started_at,
          "https");
      check(https_draft.category == "https" &&
                https_draft.summary == "GET https://example.com/ok" &&
                https_draft.fields.value("scheme", std::string()) == "https" &&
                https_draft.fields.value("url", std::string()) == "https://example.com/ok",
            "HTTPS capture draft uses the https category, scheme and URL");
      CaptureStore exportable;
      check(exportable.add_http(first_draft), "HTTP draft inserts into the capture store");
      const auto listed = exportable.list("plain-http", "example.com", 10, 0);
      const std::string capture_id =
          listed["captures"].is_array() && !listed["captures"].empty()
              ? listed["captures"][0].value("id", std::string())
              : std::string();
      nlohmann::json detail;
      check(!capture_id.empty() && exportable.get(capture_id, &detail),
            "HTTP capture detail can be fetched by id");
      CaptureExport json_export;
      CaptureExport text_export;
      check(capture_export_data(detail, "json", &json_export) &&
                json_export.filename.rfind("uvscope-capture-plain-http-", 0) == 0 &&
                json_export.filename.size() > 5 &&
                json_export.filename.substr(json_export.filename.size() - 5) == ".json" &&
                json_export.content_type.find("application/json") != std::string::npos &&
                nlohmann::json::parse(json_export.body, nullptr, false).is_object(),
            "capture export builds a JSON attachment");
      check(capture_export_data(detail, "text", &text_export) &&
                text_export.filename.size() > 4 &&
                text_export.filename.substr(text_export.filename.size() - 4) == ".txt" &&
                text_export.body.find("GET http://example.com/ok") != std::string::npos,
            "capture export builds a text attachment");
      CaptureExport bad_export;
      check(!capture_export_data(detail, "xml", &bad_export),
            "capture export rejects unknown formats");
    }
    Http1ExchangeTracker discarded;
    Http1Message orphan_response;
    orphan_response.status = 200;
    orphan_response.total_bytes = 12;
    discarded.on_response(std::move(orphan_response), 2000);
    check(discarded.take_exchanges().empty(),
          "HTTP exchange tracker discards responses without a request");
  }

  const auto temp = std::filesystem::temp_directory_path() / ("uvscope-selfcheck-" + random_hex(6));
  std::string error;
  check(ensure_directory(temp, &error), "temporary data directory created");

  // Ephemeral MITM certificate generation and certificate pair resolution.
  {
    std::string cert_pem;
    std::string key_pem;
    std::string cert_error;
    check(generate_ephemeral_certificate(&cert_pem, &key_pem, &cert_error),
          "ephemeral MITM certificate generated");
    const auto info = inspect_certificate(cert_pem, &cert_error);
    bool has_localhost = false;
    bool has_loopback_v4 = false;
    bool has_loopback_v6 = false;
    if (info.is_object() && info.contains("san") && info["san"].is_array()) {
      for (const auto& entry : info["san"]) {
        const std::string type = entry.value("type", std::string());
        const std::string value = entry.value("value", std::string());
        if (type == "DNS" && value == "localhost") has_localhost = true;
        if (type == "IP" && value == "127.0.0.1") has_loopback_v4 = true;
        if (type == "IP" && value == "::1") has_loopback_v6 = true;
      }
    }
    check(info.is_object() && has_localhost && has_loopback_v4 && has_loopback_v6,
          "ephemeral certificate carries CN=localhost SAN entries");
    const std::string signature =
        info.is_object() ? info.value("signatureAlgorithm", std::string()) : std::string();
    check(signature.find("sha256") != std::string::npos,
          "ephemeral certificate uses SHA-256 signatures");
    check(validate_certificate_pair(cert_pem, key_pem, &cert_error),
          "ephemeral certificate matches its private key");

    std::string other_cert;
    std::string other_key;
    check(generate_ephemeral_certificate(&other_cert, &other_key, &cert_error),
          "second ephemeral certificate generated");
    cert_error.clear();
    const bool mismatched = validate_certificate_pair(cert_pem, other_key, &cert_error);
    check(!mismatched && cert_error.find("certificate") != std::string::npos &&
              cert_error.find("key") != std::string::npos,
          "mismatched certificate and private key are rejected");
    cert_error.clear();
    check(!validate_certificate_pair("not a certificate", key_pem, &cert_error) &&
              !cert_error.empty(),
          "corrupted certificate PEM is rejected");

    const auto cert_root = temp / "mitm-certs";
    std::error_code ec;
    std::filesystem::create_directories(cert_root, ec);
    ResolvedCertificate resolved;
    cert_error.clear();
    check(!resolve_certificate("missing", "", "", cert_root, &resolved, &cert_error) &&
              cert_error.find("certificate not found") != std::string::npos,
          "managed certId resolution reports a missing certificate");
    const std::string cert_id = "deadbeefdeadbeefdeadbeef";
    std::filesystem::create_directories(cert_root / cert_id, ec);
    check(write_file(cert_root / cert_id / "cert.pem", cert_pem) &&
              write_file(cert_root / cert_id / "key.pem", key_pem),
          "managed test certificate files written");
    cert_error.clear();
    check(resolve_certificate(cert_id, "", "", cert_root, &resolved, &cert_error) &&
              !resolved.ephemeral && resolved.cert_pem == cert_pem &&
              resolved.key_pem == key_pem,
          "managed certId resolves cert.pem and key.pem");
    cert_error.clear();
    check(resolve_certificate("", "", "", cert_root, &resolved, &cert_error) &&
              resolved.ephemeral && !resolved.cert_pem.empty(),
          "empty listener certificate configuration resolves to an ephemeral pair");
    cert_error.clear();
    check(!resolve_certificate("", cert_pem, "", cert_root, &resolved, &cert_error),
          "resolve rejects a certificate without its private key");
  }

  // Secret store: round-trip plus the two failure directions that matter.
  {
    SecretStore secrets(temp / "secret.key");
    std::string secret_error;
    std::string encoded;
    check(secrets.encrypt("correct horse", &encoded, &secret_error),
          "secret encrypts");
    std::string decoded;
    check(secrets.decrypt(encoded, &decoded, &secret_error) &&
              decoded == "correct horse",
          "secret round-trips");
    std::string tampered = encoded;
    // Flip a base64 character that changes the decoded bytes. The second-to-last
    // character of the final group can carry only padding bits, which some
    // decoders ignore, so tamper the first base64 character (part of the IV).
    const std::size_t payload = 3;  // length of the "v1:" prefix
    if (tampered.size() > payload) {
      char& first = tampered[payload];
      first = (first == 'A') ? 'B' : 'A';
    }
    check(!secrets.decrypt(tampered, &decoded, &secret_error),
          "tampered secret is rejected");
    SecretStore other(temp / "other.key");
    check(!other.decrypt(encoded, &decoded, &secret_error),
          "a different key cannot decrypt");
  }
  Store store;
  check(store.open(temp / "uvscope.db", &error), "SQLite database opens");
  if (store.is_open()) {
    check(!store.initialized(), "fresh database needs setup");
    check(store.initialize_admin("admin", "admin-password", &error), "initial admin created");
    const auto user = store.verify_login("admin", "admin-password", &error);
    check(user.has_value(), "admin login verifies");
    if (user) {
      const std::string token = store.create_session(user->id);
      check(!token.empty(), "session created");
      const auto session = store.session_by_token(token);
      check(session.has_value() && session->user.username == "admin", "session resolves");
      store.delete_session(token);
    }
    store.close();
  } else {
    check(false, "SQLite database opens");
  }

  // Local CA lifecycle: create the root, issue a server certificate signed by
  // it (leaf + root bundle) and renew it in place.
  CertificateManager certificates(temp / "certs");
  check(!certificates.ca_exists(), "fresh vault has no local CA");
  error.clear();
  auto ca = certificates.create_ca("self-check CA", 365, &error);
  check(ca.is_object() && ca.value("ok", false), "local CA created");
  check(certificates.ca_exists(), "local CA files exist");
  GenerateCertificateInput issued_input;
  issued_input.name = "self-check leaf";
  issued_input.common_name = "localhost";
  issued_input.sans = {"localhost", "127.0.0.1"};
  issued_input.days = 30;
  error.clear();
  auto issued = certificates.issue(issued_input, &error);
  check(issued.is_object(), "CA-signed certificate issued");
  if (issued.is_object()) {
    const auto meta = issued.value("certificate", nlohmann::json::object());
    check(meta.value("source", std::string()) == "ca",
          "issued certificate records the CA source");
    const std::string issued_id = meta.value("id", std::string());
    const auto detail = certificates.get(issued_id);
    const auto parsed =
        detail.value("certificate", nlohmann::json::object())
            .value("certificate", nlohmann::json::object());
    check(parsed.value("certificateCount", 0) >= 2,
          "issued bundle contains the leaf and the CA");
    error.clear();
    auto renewed = certificates.renew(issued_id, 60, &error);
    check(renewed.is_object() &&
              renewed["certificate"].value("renewCount", 0) == 1,
          "certificate renewal updates the record");
    check(renewed.is_object() &&
              renewed["certificate"].value("keyPath", std::string()) ==
                  meta.value("keyPath", std::string()),
          "renewal keeps the certificate paths");
  }

  // Length-prefixed JSON IPC over a pipe, including spawn and clean shutdown.
  std::string self_path = options_.self_path;
  if (self_path.empty()) {
    const auto dir = executable_dir(nullptr);
#if defined(_WIN32)
    self_path = (dir / "uvscope.exe").string();
#else
    self_path = (dir / "uvscope").string();
#endif
  }
  std::string ipc_error;
  check(run_ipc_self_check(self_path, &ipc_error), "IPC child ping/pong");
  if (!ipc_error.empty()) std::printf("    %s\n", ipc_error.c_str());

  uvcpp::uvcpp_web_app local;
  local.set_host("127.0.0.1").set_port(0).set_access_log(false);
  local.get("/hello", [](uvcpp::uvcpp_web_request&, uvcpp::uvcpp_web_response& resp,
                         uvcpp::uvcpp_web_next) {
    resp.json_str("{\"hello\":true}");
    resp.end();
  });
  const int rc = local.start();
  check(rc == 0, "ephemeral HTTP server starts");
  if (rc == 0) {
    HttpProbeInput input;
    input.url = "http://127.0.0.1:" + std::to_string(local.bound_port()) + "/hello";
    const nlohmann::json result = run_http_probe(input);
    check(result.value("ok", false) && result.value("status", 0) == 200,
          "libuvcpp HTTP self-request succeeds");
    std::string proxy_child_error;
    check(run_proxy_child_self_check(self_path, local.bound_port(), &proxy_child_error),
          "IPC proxy child request");
    if (!proxy_child_error.empty()) std::printf("    %s\n", proxy_child_error.c_str());
    local.stop();
    local.join();
  }

  std::error_code ec;
  std::filesystem::remove_all(temp, ec);
  std::printf("%s: %d failure(s)\n", failures == 0 ? "self-check OK" : "self-check FAILED", failures);
  return failures == 0 ? 0 : 1;
}

}  // namespace uvscope

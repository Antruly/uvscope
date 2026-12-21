#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "capture_store.h"

namespace uvscope {

constexpr std::size_t kMysqlMaxPacketPayload = 16 * 1024 * 1024;
constexpr std::size_t kMysqlMaxSqlBytes = 256 * 1024;
constexpr std::size_t kMysqlMaxSummaryChars = 200;
constexpr std::uint64_t kMysqlMaxRowCount = 10000000ULL;

// Capability flags from the MySQL client/server protocol.
constexpr std::uint32_t kMysqlClientSsl = 0x00000800;
constexpr std::uint32_t kMysqlClientDeprecateEof = 0x01000000;
constexpr std::uint32_t kMysqlClientPluginAuth = 0x00080000;
constexpr std::uint32_t kMysqlClientQueryAttributes = 0x08000000;

struct MysqlPacket {
  std::uint8_t seq = 0;
  std::string payload;
};

// Result of trying to extract one packet from a raw byte buffer.
enum class MysqlExtractStatus { NeedMore, Packet, Error };

// Extracts one complete MySQL packet from the front of `buffer` (framing bytes
// included in the packet length). On Packet, `raw_packet` receives the exact
// wire bytes (3-byte length, seq, payload) and those bytes are removed from
// `buffer`; any trailing bytes (for example a TLS ClientHello sent right after
// an SSLRequest) stay in `buffer`. On Error the buffer is cleared.
MysqlExtractStatus extract_mysql_packet(std::string* buffer, MysqlPacket* packet,
                                        std::string* raw_packet,
                                        std::size_t max_payload = kMysqlMaxPacketPayload);

// Incremental MySQL packet framer. Handles arbitrary TCP fragmentation and
// coalescing. A payload larger than max_payload marks the framer failed and
// stops parsing (no unbounded allocation).
class MysqlFramer {
 public:
  explicit MysqlFramer(std::size_t max_payload = kMysqlMaxPacketPayload);

  void feed(const char* data, std::size_t len);
  std::vector<MysqlPacket> take_packets();
  bool failed() const { return failed_; }
  std::size_t max_payload() const { return max_payload_; }
  void fail();

 private:
  std::size_t max_payload_;
  bool failed_ = false;
  std::string buf_;
  std::vector<MysqlPacket> packets_;
};

// Handshake helpers ---------------------------------------------------------

bool looks_like_mysql_greeting(const std::string& payload);

struct MysqlGreeting {
  std::string server_version;
  std::uint32_t thread_id = 0;
  std::uint32_t capability_flags = 0;
  bool client_ssl = false;
  std::string auth_plugin_name;
  bool valid = false;
};

bool parse_greeting(const std::string& payload, MysqlGreeting* out);

// SSLRequest is a 32-byte HandshakeResponse-like payload with CLIENT_SSL set.
bool is_ssl_request(const std::string& payload);

// Non-SSLRequest handshake response: at least 32 bytes carrying capability
// flags and not an SSLRequest.
bool looks_like_handshake_response(const std::string& payload);

// Parsed outcome of one SQL command (COM_QUERY / COM_STMT_PREPARE /
// COM_INIT_DB). Only commands whose response completed produce a result.
struct MysqlResult {
  std::string sql;
  std::string command;   // "query" | "prepare" | "init_db"
  std::string database;  // populated for init_db
  bool ok = true;
  std::uint64_t affected_rows = 0;
  std::uint64_t last_insert_id = 0;
  std::uint32_t warnings = 0;
  bool has_ok_fields = false;
  std::uint32_t error_code = 0;
  std::string error_message;
  bool has_result_set = false;
  std::uint64_t row_count = 0;
  std::uint32_t column_count = 0;
  std::vector<std::string> columns;
  std::int64_t duration_ms = 0;
  std::uint64_t request_bytes = 0;
  std::uint64_t response_bytes = 0;
  bool truncated = false;
  std::string started_at;
};

// Per-connection MySQL conversation state machine. One instance consumes
// packets from both directions on the transport loop thread. Authentication
// packets produce no captures; once the server answers the handshake with
// OK/ERR, each COM_QUERY / COM_STMT_PREPARE / COM_INIT_DB whose response
// completes produces one MysqlResult. Unfinished requests at EOF are dropped.
class MysqlConversationParser {
 public:
  MysqlConversationParser();

  void on_client_packet(const MysqlPacket& packet);
  void on_server_packet(const MysqlPacket& packet);
  std::vector<MysqlResult> take_results();
  bool failed() const { return failed_; }
  bool in_command_phase() const { return phase_ == Phase::Command; }
  void fail();

 private:
  enum class Phase { Auth, Command };
  enum class RespState {
    None,
    First,
    Columns,
    AfterColumns,
    Rows,
    PrepareParams,
    PrepareParamEof,
    PrepareColumns,
    PrepareColumnEof
  };

  struct Pending {
    bool active = false;
    bool emit = false;
    std::string command;
    std::string sql;
    std::string database;
    std::int64_t started_ms = 0;
    std::string started_at;
    std::uint64_t request_bytes = 0;
    std::uint64_t response_bytes = 0;
    bool truncated = false;
  };

  void begin_pending(std::uint8_t type, const std::string& payload);
  void handle_response_packet(const std::string& payload);
  void finish_ok(std::uint64_t affected_rows, std::uint64_t last_insert_id,
                 std::uint32_t warnings, bool has_ok_fields);
  void finish_err(std::uint32_t code, const std::string& message);
  void finish_result_set();
  void complete_pending(bool ok);
  bool parse_ok_packet(const std::string& payload, std::uint64_t* affected_rows,
                       std::uint64_t* last_insert_id, std::uint32_t* warnings) const;

  Phase phase_ = Phase::Auth;
  bool handshake_response_seen_ = false;
  std::uint32_t client_caps_ = 0;
  RespState resp_state_ = RespState::None;
  Pending pending_;
  MysqlResult current_;
  std::uint32_t remaining_columns_ = 0;
  bool ok_flag_ = true;
  bool has_error_ = false;
  std::uint32_t error_code_ = 0;
  std::string error_message_;
  bool has_ok_fields_ = false;
  std::uint64_t affected_rows_ = 0;
  std::uint64_t last_insert_id_ = 0;
  std::uint32_t warnings_ = 0;
  bool has_result_set_ = false;
  std::uint64_t row_count_ = 0;
  std::uint32_t column_count_ = 0;
  std::vector<std::string> columns_;
  std::uint32_t prepare_params_ = 0;
  std::uint32_t prepare_columns_ = 0;
  bool local_infile_ = false;
  bool discard_next_server_ = false;
  bool failed_ = false;
  std::deque<MysqlResult> results_;
};

// Builds the CaptureDraft for one completed SQL command. `category` is
// "plain-mysql" or "mysql-tls".
CaptureDraft build_mysql_capture_draft(const MysqlResult& result,
                                       const std::string& session_id,
                                       const std::string& category);

}  // namespace uvscope

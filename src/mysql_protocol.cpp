#include "mysql_protocol.h"

#include <algorithm>
#include <chrono>

#include "util.h"

namespace uvscope {
namespace {

std::int64_t steady_now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::uint32_t read_u16_le(const std::string& s, std::size_t pos) {
  return static_cast<std::uint32_t>(static_cast<unsigned char>(s[pos])) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[pos + 1])) << 8);
}

std::uint32_t read_u24_le(const std::string& s, std::size_t pos) {
  return static_cast<std::uint32_t>(static_cast<unsigned char>(s[pos])) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[pos + 1])) << 8) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[pos + 2])) << 16);
}

std::uint32_t read_u32_le(const std::string& s, std::size_t pos) {
  return static_cast<std::uint32_t>(static_cast<unsigned char>(s[pos])) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[pos + 1])) << 8) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[pos + 2])) << 16) |
         (static_cast<std::uint32_t>(static_cast<unsigned char>(s[pos + 3])) << 24);
}

std::uint64_t read_u64_le(const std::string& s, std::size_t pos) {
  std::uint64_t value = 0;
  for (int i = 7; i >= 0; --i) {
    value = (value << 8) | static_cast<unsigned char>(s[pos + static_cast<std::size_t>(i)]);
  }
  return value;
}

bool read_lenenc_int(const std::string& s, std::size_t* pos, std::uint64_t* out) {
  if (pos == nullptr || out == nullptr || *pos >= s.size()) return false;
  const unsigned char first = static_cast<unsigned char>(s[*pos]);
  if (first < 0xfb) {
    *out = first;
    ++(*pos);
    return true;
  }
  if (first == 0xfc) {
    if (*pos + 3 > s.size()) return false;
    *out = read_u16_le(s, *pos + 1);
    *pos += 3;
    return true;
  }
  if (first == 0xfd) {
    if (*pos + 4 > s.size()) return false;
    *out = read_u24_le(s, *pos + 1);
    *pos += 4;
    return true;
  }
  if (first == 0xfe) {
    if (*pos + 9 > s.size()) return false;
    *out = read_u64_le(s, *pos + 1);
    *pos += 9;
    return true;
  }
  return false;  // 0xfb (NULL) or 0xff (invalid)
}

bool read_lenenc_string(const std::string& s, std::size_t* pos, std::string* out) {
  if (pos == nullptr || *pos >= s.size()) return false;
  if (static_cast<unsigned char>(s[*pos]) == 0xfb) {
    ++(*pos);
    if (out) out->clear();
    return true;
  }
  std::uint64_t len = 0;
  if (!read_lenenc_int(s, pos, &len)) return false;
  if (len > s.size() - *pos) return false;
  if (out) out->assign(s, *pos, static_cast<std::size_t>(len));
  *pos += static_cast<std::size_t>(len);
  return true;
}

bool skip_bytes(const std::string& s, std::size_t* pos, std::size_t count) {
  if (pos == nullptr || *pos > s.size() || count > s.size() - *pos) return false;
  *pos += count;
  return true;
}

bool skip_binary_parameter_value(const std::string& s, std::size_t* pos,
                                 std::uint8_t type) {
  switch (type) {
    case 0x06:  // MYSQL_TYPE_NULL
      return true;
    case 0x01:  // MYSQL_TYPE_TINY
    case 0x0d:  // MYSQL_TYPE_YEAR
      return skip_bytes(s, pos, 1);
    case 0x02:  // MYSQL_TYPE_SHORT
      return skip_bytes(s, pos, 2);
    case 0x03:  // MYSQL_TYPE_LONG
    case 0x09:  // MYSQL_TYPE_INT24
    case 0x04:  // MYSQL_TYPE_FLOAT
      return skip_bytes(s, pos, 4);
    case 0x08:  // MYSQL_TYPE_LONGLONG
    case 0x05:  // MYSQL_TYPE_DOUBLE
      return skip_bytes(s, pos, 8);
    case 0x07:  // MYSQL_TYPE_TIMESTAMP
    case 0x0a:  // MYSQL_TYPE_DATE
    case 0x0b:  // MYSQL_TYPE_TIME
    case 0x0c:  // MYSQL_TYPE_DATETIME
      // Temporal binary protocol values are prefixed by a length byte (0..11).
      return read_lenenc_string(s, pos, nullptr);
    case 0x00:  // MYSQL_TYPE_DECIMAL
    case 0x0f:  // MYSQL_TYPE_VARCHAR
    case 0x10:  // MYSQL_TYPE_BIT
    case 0x14:  // MYSQL_TYPE_TYPED_ARRAY
    case 0xf5:  // MYSQL_TYPE_JSON
    case 0xf6:  // MYSQL_TYPE_NEWDECIMAL
    case 0xf7:  // MYSQL_TYPE_ENUM
    case 0xf8:  // MYSQL_TYPE_SET
    case 0xf9:  // MYSQL_TYPE_TINY_BLOB
    case 0xfa:  // MYSQL_TYPE_MEDIUM_BLOB
    case 0xfb:  // MYSQL_TYPE_LONG_BLOB
    case 0xfc:  // MYSQL_TYPE_BLOB
    case 0xfd:  // MYSQL_TYPE_VAR_STRING
    case 0xfe:  // MYSQL_TYPE_STRING
    case 0xff:  // MYSQL_TYPE_GEOMETRY
      return read_lenenc_string(s, pos, nullptr);
    default:
      return false;
  }
}

// Extracts the SQL text from a COM_QUERY payload body (the bytes after the
// command byte). When the client negotiated CLIENT_QUERY_ATTRIBUTES, the body
// starts with parameter_count/parameter_set_count and optional parameter
// definitions/values before the SQL text.
bool extract_com_query_sql(const std::string& body, std::uint32_t client_caps,
                           std::string* sql) {
  if ((client_caps & kMysqlClientQueryAttributes) == 0) {
    if (sql) *sql = body;
    return true;
  }
  std::size_t pos = 0;
  std::uint64_t parameter_count = 0;
  std::uint64_t parameter_set_count = 0;
  if (!read_lenenc_int(body, &pos, &parameter_count)) return false;
  if (!read_lenenc_int(body, &pos, &parameter_set_count)) return false;
  if (parameter_set_count != 1) return false;
  if (parameter_count == 0) {
    if (sql) sql->assign(body, pos, body.size() - pos);
    return true;
  }
  if (parameter_count > body.size()) return false;
  const std::size_t bitmap_len =
      static_cast<std::size_t>((parameter_count + 7) / 8);
  if (pos > body.size() || bitmap_len > body.size() - pos) return false;
  const std::size_t bitmap_start = pos;
  pos += bitmap_len;
  if (pos >= body.size()) return false;
  if (static_cast<unsigned char>(body[pos]) != 1) return false;  // bind flag
  ++pos;

  std::vector<std::uint8_t> types;
  types.reserve(static_cast<std::size_t>(parameter_count));
  for (std::uint64_t i = 0; i < parameter_count; ++i) {
    if (pos > body.size() || body.size() - pos < 2) return false;
    const std::uint8_t type = static_cast<std::uint8_t>(body[pos]);
    pos += 2;  // type (low byte) + flags (high byte)
    if (!read_lenenc_string(body, &pos, nullptr)) return false;
    types.push_back(type);
  }
  for (std::uint64_t i = 0; i < parameter_count; ++i) {
    const bool is_null =
        (static_cast<unsigned char>(body[bitmap_start + i / 8]) &
         (1u << (i % 8))) != 0;
    if (is_null) continue;
    if (!skip_binary_parameter_value(body, &pos, types[static_cast<std::size_t>(i)])) {
      return false;
    }
  }
  if (sql) sql->assign(body, pos, body.size() - pos);
  return true;
}

std::string single_line_sql(const std::string& sql) {
  std::string out;
  out.reserve(std::min<std::size_t>(sql.size(), kMysqlMaxSummaryChars));
  for (unsigned char c : sql) {
    if (out.size() >= kMysqlMaxSummaryChars) break;
    if (c == '\r' || c == '\n' || c == '\t') {
      out.push_back(' ');
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return trim(out);
}

bool is_eof_packet(const std::string& payload) {
  return !payload.empty() && static_cast<unsigned char>(payload[0]) == 0xfe &&
         payload.size() < 9;
}

}  // namespace

MysqlExtractStatus extract_mysql_packet(std::string* buffer, MysqlPacket* packet,
                                        std::string* raw_packet,
                                        std::size_t max_payload) {
  if (buffer == nullptr || packet == nullptr) return MysqlExtractStatus::Error;
  if (buffer->size() < 4) return MysqlExtractStatus::NeedMore;
  const std::uint32_t length =
      static_cast<std::uint32_t>(static_cast<unsigned char>((*buffer)[0])) |
      (static_cast<std::uint32_t>(static_cast<unsigned char>((*buffer)[1])) << 8) |
      (static_cast<std::uint32_t>(static_cast<unsigned char>((*buffer)[2])) << 16);
  if (length > max_payload) {
    buffer->clear();
    return MysqlExtractStatus::Error;
  }
  if (buffer->size() < 4 + static_cast<std::size_t>(length)) {
    return MysqlExtractStatus::NeedMore;
  }
  packet->seq = static_cast<std::uint8_t>((*buffer)[3]);
  packet->payload.assign(*buffer, 4, static_cast<std::size_t>(length));
  if (raw_packet != nullptr) {
    raw_packet->assign(*buffer, 0, 4 + static_cast<std::size_t>(length));
  }
  buffer->erase(0, 4 + static_cast<std::size_t>(length));
  return MysqlExtractStatus::Packet;
}

MysqlFramer::MysqlFramer(std::size_t max_payload)
    : max_payload_(max_payload == 0 ? kMysqlMaxPacketPayload : max_payload) {}

void MysqlFramer::fail() {
  failed_ = true;
  buf_.clear();
  packets_.clear();
}

void MysqlFramer::feed(const char* data, std::size_t len) {
  if (failed_ || data == nullptr || len == 0) return;
  buf_.append(data, len);
  while (!failed_ && buf_.size() >= 4) {
    const std::uint32_t length =
        static_cast<std::uint32_t>(static_cast<unsigned char>(buf_[0])) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(buf_[1])) << 8) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(buf_[2])) << 16);
    if (length > max_payload_) {
      fail();
      return;
    }
    const std::size_t total = 4 + static_cast<std::size_t>(length);
    if (buf_.size() < total) break;
    MysqlPacket packet;
    packet.seq = static_cast<std::uint8_t>(buf_[3]);
    packet.payload.assign(buf_, 4, static_cast<std::size_t>(length));
    packets_.push_back(std::move(packet));
    buf_.erase(0, total);
  }
}

std::vector<MysqlPacket> MysqlFramer::take_packets() {
  std::vector<MysqlPacket> out;
  out.swap(packets_);
  return out;
}

bool looks_like_mysql_greeting(const std::string& payload) {
  if (payload.empty()) return false;
  return static_cast<unsigned char>(payload[0]) == 0x0a;
}

bool parse_greeting(const std::string& payload, MysqlGreeting* out) {
  if (out == nullptr) return false;
  *out = MysqlGreeting();
  if (!looks_like_mysql_greeting(payload)) return false;
  std::size_t pos = 1;
  const std::size_t version_end = payload.find('\0', pos);
  if (version_end == std::string::npos) return false;
  out->server_version = payload.substr(pos, version_end - pos);
  pos = version_end + 1;
  if (pos + 4 > payload.size()) return false;
  out->thread_id = read_u32_le(payload, pos);
  pos += 4;
  // auth-plugin-data-part-1 (8) + filler (1) + capability flags lower (2)
  if (pos + 11 > payload.size()) return false;
  pos += 9;
  std::uint32_t caps = read_u16_le(payload, pos);
  pos += 2;
  // charset (1) + status flags (2) + capability flags upper (2)
  if (pos + 1 > payload.size()) return false;
  pos += 1;
  if (pos + 2 > payload.size()) return false;
  pos += 2;
  if (pos + 2 <= payload.size()) {
    caps |= read_u16_le(payload, pos) << 16;
    pos += 2;
  }
  out->capability_flags = caps;
  out->client_ssl = (caps & kMysqlClientSsl) != 0;
  // auth-plugin-data length (1) + reserved (10) + auth-plugin-data-part-2
  std::uint32_t auth_len = 0;
  if (pos + 1 <= payload.size()) {
    auth_len = static_cast<unsigned char>(payload[pos]);
    pos += 1;
    if (pos + 10 <= payload.size()) {
      pos += 10;
    } else {
      pos = payload.size();
    }
    if (pos < payload.size()) {
      std::size_t part2 = auth_len > 8 ? static_cast<std::size_t>(auth_len - 8) : 13;
      if (part2 < 13) part2 = 13;
      pos = std::min(payload.size(), pos + part2);
    }
  } else {
    pos = payload.size();
  }
  if ((caps & kMysqlClientPluginAuth) != 0 && pos < payload.size()) {
    const std::size_t name_end = payload.find('\0', pos);
    const std::size_t end = name_end == std::string::npos ? payload.size() : name_end;
    out->auth_plugin_name = payload.substr(pos, end - pos);
  }
  out->valid = true;
  return true;
}

bool is_ssl_request(const std::string& payload) {
  if (payload.size() != 32) return false;
  return (read_u32_le(payload, 0) & kMysqlClientSsl) != 0;
}

bool looks_like_handshake_response(const std::string& payload) {
  return payload.size() >= 32 && !is_ssl_request(payload);
}

MysqlConversationParser::MysqlConversationParser() = default;

void MysqlConversationParser::fail() {
  failed_ = true;
  pending_ = Pending();
  resp_state_ = RespState::None;
}

void MysqlConversationParser::begin_pending(std::uint8_t type,
                                            const std::string& body) {
  pending_ = Pending();
  resp_state_ = RespState::None;
  ok_flag_ = true;
  has_error_ = false;
  error_code_ = 0;
  error_message_.clear();
  has_ok_fields_ = false;
  affected_rows_ = 0;
  last_insert_id_ = 0;
  warnings_ = 0;
  has_result_set_ = false;
  row_count_ = 0;
  column_count_ = 0;
  columns_.clear();
  prepare_params_ = 0;
  prepare_columns_ = 0;

  bool expects_response = true;
  switch (type) {
    case 0x03:  // COM_QUERY
      pending_.command = "query";
      {
        std::string sql;
        if (extract_com_query_sql(body, client_caps_, &sql)) {
          pending_.emit = true;
          pending_.sql = std::move(sql);
          if (pending_.sql.size() > kMysqlMaxSqlBytes) {
            pending_.sql.resize(kMysqlMaxSqlBytes);
            pending_.truncated = true;
          }
        } else {
          // Malformed query attributes: drop this capture but still consume
          // the server response to keep later commands aligned.
          pending_.emit = false;
        }
      }
      break;
    case 0x16:  // COM_STMT_PREPARE
      pending_.command = "prepare";
      pending_.emit = true;
      pending_.sql = body;
      if (body.size() > kMysqlMaxSqlBytes) {
        pending_.sql.resize(kMysqlMaxSqlBytes);
        pending_.truncated = true;
      }
      break;
    case 0x02:  // COM_INIT_DB
      pending_.command = "init_db";
      pending_.emit = true;
      pending_.database = body;
      if (body.size() > kMysqlMaxSqlBytes) {
        pending_.database.resize(kMysqlMaxSqlBytes);
        pending_.truncated = true;
      }
      break;
    case 0x01:  // COM_QUIT
    case 0x18:  // COM_STMT_SEND_LONG_DATA
    case 0x19:  // COM_STMT_CLOSE
      expects_response = false;
      break;
    default:
      pending_.emit = false;
      break;
  }
  if (!expects_response) return;
  pending_.active = true;
  pending_.started_ms = steady_now_ms();
  pending_.request_bytes = 4 + 1 + body.size();
  resp_state_ = RespState::First;
}

void MysqlConversationParser::on_client_packet(const MysqlPacket& packet) {
  if (failed_) return;
  const std::string& payload = packet.payload;
  if (phase_ == Phase::Auth) {
    if (is_ssl_request(payload) || looks_like_handshake_response(payload)) {
      if (payload.size() >= 4) client_caps_ = read_u32_le(payload, 0);
    }
    if (looks_like_handshake_response(payload)) {
      handshake_response_seen_ = true;
    }
    return;
  }
  if (local_infile_) {
    if (payload.empty()) {
      local_infile_ = false;
      discard_next_server_ = true;
    }
    return;
  }
  if (payload.empty()) return;
  if (pending_.active) {
    // The client started a new command before the previous response completed:
    // drop the unfinished request instead of mispairing the responses.
    pending_ = Pending();
    resp_state_ = RespState::None;
  }
  const std::uint8_t type = static_cast<std::uint8_t>(payload[0]);
  begin_pending(type, payload.substr(1));
}

void MysqlConversationParser::on_server_packet(const MysqlPacket& packet) {
  if (failed_) return;
  const std::string& payload = packet.payload;
  if (phase_ == Phase::Auth) {
    if (payload.empty() || !handshake_response_seen_) return;
    const std::uint8_t first = static_cast<std::uint8_t>(payload[0]);
    if (first == 0x00 || first == 0xff) {
      phase_ = Phase::Command;
      handshake_response_seen_ = false;
      resp_state_ = RespState::None;
      pending_ = Pending();
    }
    return;
  }
  if (discard_next_server_) {
    discard_next_server_ = false;
    return;
  }
  if (local_infile_) return;
  if (!pending_.active) return;
  pending_.response_bytes += 4 + payload.size();
  handle_response_packet(payload);
}

bool MysqlConversationParser::parse_ok_packet(const std::string& payload,
                                              std::uint64_t* affected_rows,
                                              std::uint64_t* last_insert_id,
                                              std::uint32_t* warnings) const {
  if (payload.empty() || static_cast<unsigned char>(payload[0]) != 0x00) return false;
  std::size_t pos = 1;
  std::uint64_t affected = 0;
  std::uint64_t last_id = 0;
  std::uint32_t warn = 0;
  if (!read_lenenc_int(payload, &pos, &affected)) return false;
  if (!read_lenenc_int(payload, &pos, &last_id)) return false;
  if (pos + 2 <= payload.size()) pos += 2;  // status flags
  if (pos + 2 <= payload.size()) warn = read_u16_le(payload, pos);
  if (affected_rows) *affected_rows = affected;
  if (last_insert_id) *last_insert_id = last_id;
  if (warnings) *warnings = warn;
  return true;
}

void MysqlConversationParser::finish_ok(std::uint64_t affected_rows,
                                        std::uint64_t last_insert_id,
                                        std::uint32_t warnings, bool has_ok_fields) {
  ok_flag_ = true;
  has_error_ = false;
  has_ok_fields_ = has_ok_fields;
  affected_rows_ = affected_rows;
  last_insert_id_ = last_insert_id;
  warnings_ = warnings;
}

void MysqlConversationParser::finish_err(std::uint32_t code, const std::string& message) {
  ok_flag_ = false;
  has_error_ = true;
  error_code_ = code;
  error_message_ = message;
  has_ok_fields_ = false;
  has_result_set_ = false;
  row_count_ = 0;
  column_count_ = 0;
  columns_.clear();
}

void MysqlConversationParser::finish_result_set() {
  ok_flag_ = true;
  has_result_set_ = true;
}

void MysqlConversationParser::complete_pending(bool ok) {
  if (!pending_.active) return;
  pending_.active = false;
  resp_state_ = RespState::None;
  if (!pending_.emit) {
    pending_ = Pending();
    return;
  }
  MysqlResult result;
  result.sql = pending_.sql;
  result.command = pending_.command;
  result.database = pending_.database;
  result.ok = ok_flag_ && ok;
  if (has_error_) {
    result.error_code = error_code_;
    result.error_message = error_message_;
  }
  if (has_ok_fields_ && result.ok) {
    result.has_ok_fields = true;
    result.affected_rows = affected_rows_;
    result.last_insert_id = last_insert_id_;
    result.warnings = warnings_;
  }
  if (has_result_set_ && result.ok) {
    result.has_result_set = true;
    result.row_count = row_count_;
    result.column_count = column_count_;
    result.columns = columns_;
  }
  const std::int64_t elapsed = steady_now_ms() - pending_.started_ms;
  result.duration_ms = elapsed > 0 ? elapsed : 0;
  result.request_bytes = pending_.request_bytes;
  result.response_bytes = pending_.response_bytes;
  result.truncated = pending_.truncated;
  results_.push_back(std::move(result));
  pending_ = Pending();
}

void MysqlConversationParser::handle_response_packet(const std::string& payload) {
  if (payload.empty()) return;
  const std::uint8_t first = static_cast<std::uint8_t>(payload[0]);
  switch (resp_state_) {
    case RespState::First: {
      if (first == 0x00) {
        if (pending_.command == "prepare") {
          // COM_STMT_PREPARE_OK: status(1), statement id(4), num columns(2),
          // num params(2), reserved(1), warning count(2).
          ok_flag_ = true;
          has_ok_fields_ = false;
          if (payload.size() >= 9) {
            prepare_columns_ = read_u16_le(payload, 5);
            prepare_params_ = read_u16_le(payload, 7);
          }
          if (prepare_params_ > 0) {
            remaining_columns_ = prepare_params_;
            resp_state_ = RespState::PrepareParams;
          } else if (prepare_columns_ > 0) {
            remaining_columns_ = prepare_columns_;
            resp_state_ = RespState::PrepareColumns;
          } else {
            complete_pending(true);
          }
          return;
        }
        std::uint64_t affected = 0;
        std::uint64_t last_id = 0;
        std::uint32_t warn = 0;
        const bool parsed = parse_ok_packet(payload, &affected, &last_id, &warn);
        finish_ok(parsed ? affected : 0, parsed ? last_id : 0, parsed ? warn : 0, true);
        complete_pending(true);
        return;
      }
      if (first == 0xff) {
        std::uint32_t code = payload.size() >= 3 ? read_u16_le(payload, 1) : 0;
        std::size_t pos = std::min<std::size_t>(3, payload.size());
        if (pos < payload.size() && payload[pos] == '#' && pos + 6 <= payload.size()) {
          pos += 6;  // '#' + 5-byte SQLSTATE
        }
        finish_err(code, payload.substr(pos));
        complete_pending(false);
        return;
      }
      if (first == 0xfb) {
        // LOCAL INFILE: treat the command as complete and ignore the file
        // transfer that follows.
        local_infile_ = true;
        finish_ok(0, 0, 0, false);
        complete_pending(true);
        return;
      }
      std::size_t pos = 0;
      std::uint64_t columns = 0;
      if (!read_lenenc_int(payload, &pos, &columns) || columns > 65535) {
        // Malformed result set header: drop this request, keep the parser
        // available for subsequent commands.
        complete_pending(false);
        return;
      }
      column_count_ = static_cast<std::uint32_t>(columns);
      columns_.clear();
      has_result_set_ = true;
      row_count_ = 0;
      if (columns == 0) {
        complete_pending(true);
        return;
      }
      remaining_columns_ = static_cast<std::uint32_t>(columns);
      resp_state_ = RespState::Columns;
      return;
    }
    case RespState::Columns: {
      std::size_t pos = 0;
      std::string name;
      bool ok_name = true;
      for (int i = 0; i < 6; ++i) {
        std::string field;
        if (!read_lenenc_string(payload, &pos, &field)) {
          ok_name = false;
          break;
        }
        if (i == 4) name = field;
      }
      columns_.push_back(ok_name ? name : std::string());
      if (remaining_columns_ > 0) --remaining_columns_;
      if (remaining_columns_ == 0) {
        if ((client_caps_ & kMysqlClientDeprecateEof) != 0) {
          resp_state_ = RespState::Rows;
        } else {
          resp_state_ = RespState::AfterColumns;
        }
      }
      return;
    }
    case RespState::AfterColumns: {
      if (is_eof_packet(payload) || first == 0x00) {
        resp_state_ = RespState::Rows;
        return;
      }
      // Servers with CLIENT_DEPRECATE_EOF (or a missing terminator) start the
      // rows directly: fall through and treat this packet as the first row.
      resp_state_ = RespState::Rows;
      break;
    }
    case RespState::Rows: {
      bool terminator = false;
      if (first == 0xfe) {
        if (payload.size() < 9) {
          terminator = true;
        } else if ((client_caps_ & kMysqlClientDeprecateEof) != 0) {
          terminator = true;
        }
      }
      if (terminator) {
        finish_result_set();
        complete_pending(true);
        return;
      }
      if (row_count_ < kMysqlMaxRowCount) ++row_count_;
      return;
    }
    case RespState::PrepareParams: {
      if (remaining_columns_ > 0) --remaining_columns_;
      if (remaining_columns_ > 0) return;
      if ((client_caps_ & kMysqlClientDeprecateEof) != 0) {
        if (prepare_columns_ > 0) {
          remaining_columns_ = prepare_columns_;
          resp_state_ = RespState::PrepareColumns;
        } else {
          complete_pending(true);
        }
      } else {
        resp_state_ = RespState::PrepareParamEof;
      }
      return;
    }
    case RespState::PrepareParamEof: {
      if (prepare_columns_ > 0) {
        remaining_columns_ = prepare_columns_;
        resp_state_ = RespState::PrepareColumns;
      } else {
        complete_pending(true);
      }
      return;
    }
    case RespState::PrepareColumns: {
      if (remaining_columns_ > 0) --remaining_columns_;
      if (remaining_columns_ > 0) return;
      if ((client_caps_ & kMysqlClientDeprecateEof) != 0) {
        complete_pending(true);
      } else {
        resp_state_ = RespState::PrepareColumnEof;
      }
      return;
    }
    case RespState::PrepareColumnEof:
      complete_pending(true);
      return;
    case RespState::None:
      return;
  }
  // Fallthrough from AfterColumns into Rows handling of the same packet.
  if (resp_state_ == RespState::Rows) {
    // Deliberately re-enter through the Rows case logic.
    handle_response_packet(payload);
  }
}

std::vector<MysqlResult> MysqlConversationParser::take_results() {
  std::vector<MysqlResult> out;
  out.reserve(results_.size());
  while (!results_.empty()) {
    out.push_back(std::move(results_.front()));
    results_.pop_front();
  }
  return out;
}

CaptureDraft build_mysql_capture_draft(const MysqlResult& result,
                                       const std::string& session_id,
                                       const std::string& category) {
  CaptureDraft draft;
  draft.session_id = session_id;
  draft.category = category.empty() ? std::string("plain-mysql") : category;

  std::string sql = result.sql;
  bool truncated = result.truncated;
  if (sql.size() > kMysqlMaxSqlBytes) {
    sql.resize(kMysqlMaxSqlBytes);
    truncated = true;
  }

  std::string summary_src;
  if (result.command == "init_db") {
    summary_src = "USE " + result.database;
  } else {
    summary_src = sql;
  }
  std::string summary = single_line_sql(summary_src);
  if (summary.size() > kMysqlMaxSummaryChars) {
    summary.resize(kMysqlMaxSummaryChars);
  }
  if (summary.empty()) summary = result.command.empty() ? "mysql" : result.command;
  draft.summary = summary;
  draft.truncated = truncated;

  nlohmann::json columns = nlohmann::json::array();
  for (const auto& column : result.columns) columns.push_back(column);

  nlohmann::json fields = nlohmann::json::object();
  fields["sql"] = sql;
  fields["command"] = result.command;
  fields["database"] = result.database;
  fields["ok"] = result.ok;
  fields["errorCode"] = result.error_code;
  fields["errorMessage"] = result.error_message;
  fields["rowCount"] = result.row_count;
  fields["columnCount"] = result.column_count;
  fields["columns"] = std::move(columns);
  fields["durationMs"] = result.duration_ms;
  fields["requestBytes"] = result.request_bytes;
  fields["responseBytes"] = result.response_bytes;
  if (result.has_ok_fields) {
    fields["affectedRows"] = result.affected_rows;
    fields["lastInsertId"] = result.last_insert_id;
    fields["warnings"] = result.warnings;
  }
  fields["bytes"] = result.request_bytes + result.response_bytes;
  draft.fields = std::move(fields);
  return draft;
}

}  // namespace uvscope

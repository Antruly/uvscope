#include "protocol_sniff.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "capture_store.h"
#include "util.h"

namespace uvscope {
namespace {

constexpr std::size_t kMaxHttpHeaderBytes = 128 * 1024;
constexpr std::size_t kMaxChunkLineBytes = 1024;
constexpr std::uint64_t kMaxBodyBytes = 1024ULL * 1024 * 1024;
constexpr std::size_t kMaxTlsRecordPayload = 32 * 1024;
constexpr std::size_t kMaxTlsHandshakeBytes = 256 * 1024;
constexpr std::size_t kMaxTlsClientHelloBytes = 256 * 1024;

bool is_token_char(unsigned char c) {
  return c > 0x20 && c < 0x7F && c != '(' && c != ')' && c != '<' && c != '>' &&
         c != '@' && c != ',' && c != ';' && c != ':' && c != '\\' && c != '"' &&
         c != '/' && c != '[' && c != ']' && c != '?' && c != '=' && c != '{' &&
         c != '}' && c != ' ';
}

std::uint16_t read_u16(const char* p) {
  return static_cast<std::uint16_t>((static_cast<unsigned char>(p[0]) << 8) |
                                    static_cast<unsigned char>(p[1]));
}

bool parse_u64_dec(const std::string& text, std::uint64_t* out) {
  const std::string value = trim(text);
  if (value.empty()) return false;
  std::uint64_t result = 0;
  for (unsigned char c : value) {
    if (!std::isdigit(c)) return false;
    const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
    if (result > (kMaxBodyBytes - digit) / 10) return false;
    result = result * 10 + digit;
  }
  *out = result;
  return true;
}

bool contains_chunked(const std::string& value) {
  std::string lower_value = lower(value);
  std::size_t start = 0;
  while (start <= lower_value.size()) {
    const std::size_t comma = lower_value.find(',', start);
    const std::string part = trim(comma == std::string::npos
                                      ? lower_value.substr(start)
                                      : lower_value.substr(start, comma - start));
    if (part == "chunked") return true;
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return false;
}

std::string header_value(const std::vector<HttpHeader>& headers, const std::string& name) {
  const std::string wanted = lower(name);
  for (const auto& header : headers) {
    if (lower(header.name) == wanted) return header.value;
  }
  return {};
}

}  // namespace

std::string tls_version_name(std::uint16_t version) {
  switch (version) {
    case 0x0304: return "TLSv1.3";
    case 0x0303: return "TLSv1.2";
    case 0x0302: return "TLSv1.1";
    case 0x0301: return "TLSv1.0";
    case 0x0300: return "SSLv3";
    default: {
      static const char* kHex = "0123456789abcdef";
      std::string out = "0x";
      out.push_back(kHex[(version >> 12) & 0xF]);
      out.push_back(kHex[(version >> 8) & 0xF]);
      out.push_back(kHex[(version >> 4) & 0xF]);
      out.push_back(kHex[version & 0xF]);
      return out;
    }
  }
}

bool looks_like_http_method_prefix(const std::string& bytes) {
  static const char* kMethods[] = {"GET ", "POST ", "PUT ", "DELETE ", "HEAD ",
                                   "OPTIONS ", "PATCH ", "CONNECT ", "TRACE "};
  for (const char* method : kMethods) {
    const std::size_t n = std::strlen(method);
    if (bytes.size() >= n && bytes.compare(0, n, method) == 0) return true;
    if (bytes.size() < n && std::strncmp(bytes.data(), method, bytes.size()) == 0) {
      // Prefix of a known method: keep waiting for more bytes.
      return true;
    }
  }
  return false;
}

HttpPrefix classify_http_method_prefix(const std::string& bytes) {
  static const char* kMethods[] = {"GET ", "POST ", "PUT ", "DELETE ", "HEAD ",
                                   "OPTIONS ", "PATCH ", "CONNECT ", "TRACE "};
  if (bytes.empty()) return HttpPrefix::NeedMore;
  bool possible = false;
  for (const char* method : kMethods) {
    const std::size_t n = std::strlen(method);
    const std::size_t common = std::min(bytes.size(), n);
    if (std::memcmp(bytes.data(), method, common) != 0) continue;
    if (bytes.size() >= n) return HttpPrefix::Http;
    possible = true;
  }
  return possible ? HttpPrefix::NeedMore : HttpPrefix::Other;
}

ForwardProtocol classify_forward_prefix(const std::string& bytes) {
  if (bytes.empty()) return ForwardProtocol::NeedMore;
  if (static_cast<unsigned char>(bytes[0]) == 0x16) return ForwardProtocol::Tls;
  switch (classify_http_method_prefix(bytes)) {
    case HttpPrefix::Http: return ForwardProtocol::Http;
    case HttpPrefix::NeedMore: return ForwardProtocol::NeedMore;
    case HttpPrefix::Other: break;
  }
  return ForwardProtocol::Other;
}

void Http1ExchangeTracker::on_request(Http1Message message, std::int64_t now_ms,
                                      std::string now_iso) {
  Pending pending;
  pending.message = std::move(message);
  pending.started_ms = now_ms;
  pending.started_at = std::move(now_iso);
  pending_.push_back(std::move(pending));
}

void Http1ExchangeTracker::on_response(Http1Message message, std::int64_t now_ms) {
  // Interim 1xx responses (except the 101 upgrade) belong to the same request.
  if (message.status >= 100 && message.status < 200 && message.status != 101) {
    return;
  }
  if (pending_.empty()) return;  // response without an observed request
  Pending pending = std::move(pending_.front());
  pending_.pop_front();
  HttpExchange exchange;
  exchange.request = std::move(pending.message);
  exchange.response = std::move(message);
  exchange.started_ms = pending.started_ms;
  exchange.duration_ms = std::max<std::int64_t>(0, now_ms - pending.started_ms);
  exchange.started_at = std::move(pending.started_at);
  exchanges_.push_back(std::move(exchange));
}

std::vector<HttpExchange> Http1ExchangeTracker::take_exchanges() {
  std::vector<HttpExchange> out;
  out.swap(exchanges_);
  return out;
}

void Http1ExchangeTracker::clear() {
  pending_.clear();
  exchanges_.clear();
}

namespace {

nlohmann::json headers_json(const std::vector<HttpHeader>& headers) {
  nlohmann::json out = nlohmann::json::array();
  for (const auto& header : headers) {
    out.push_back({{"name", header.name}, {"value", header.value}});
  }
  return out;
}

}  // namespace

CaptureDraft build_http_capture_draft(const Http1Message& request,
                                      const Http1Message& response,
                                      const std::string& session_id,
                                      const std::string& fallback_host,
                                      std::int64_t started_ms,
                                      std::int64_t duration_ms,
                                      const std::string& started_at,
                                      const std::string& scheme) {
  (void)started_ms;
  const bool https = scheme == "https";
  std::string host = trim(header_value(request.headers, "host"));
  if (host.empty()) host = fallback_host;
  const std::string target = request.target;
  std::string url;
  std::string path;
  if (target.rfind("http://", 0) == 0 || target.rfind("https://", 0) == 0) {
    url = target;
    const std::size_t scheme_end = target.find("://") + 3;
    const std::size_t slash = target.find('/', scheme_end);
    path = slash == std::string::npos ? std::string("/") : target.substr(slash);
    if (trim(header_value(request.headers, "host")).empty()) {
      const std::size_t authority_end = target.find('/', scheme_end);
      host = target.substr(scheme_end, authority_end == std::string::npos
                                           ? std::string::npos
                                           : authority_end - scheme_end);
    }
  } else {
    url = (https ? "https://" : "http://") + host + target;
    path = target;
  }
  const std::string content_type = trim(header_value(response.headers, "content-type"));
  CaptureDraft draft;
  draft.session_id = session_id;
  draft.category = https ? "https" : "plain-http";
  draft.summary = request.method + " " + url;
  draft.fields = {{"method", request.method},
                  {"scheme", https ? "https" : "http"},
                  {"host", host},
                  {"url", url},
                  {"path", path},
                  {"status", response.status},
                  {"requestHeaders", headers_json(request.headers)},
                  {"responseHeaders", headers_json(response.headers)},
                  {"contentType", content_type},
                  {"requestBytes", request.total_bytes},
                  {"responseBytes", response.total_bytes},
                  {"startedAt", started_at},
                  {"durationMs", std::max<std::int64_t>(0, duration_ms)}};
  draft.request_body = request.body;
  draft.request_body_length = request.body_length;
  draft.request_body_truncated = request.body_truncated ||
                                 request.body_length > request.body.size();
  draft.response_body = response.body;
  draft.response_body_length = response.body_length;
  draft.response_body_truncated = response.body_truncated ||
                                  response.body_length > response.body.size();
  draft.truncated = draft.request_body_truncated || draft.response_body_truncated;
  return draft;
}

Http1Parser::Http1Parser(bool request_side) : request_side_(request_side) {}

void Http1Parser::fail() {
  failed_ = true;
  buf_.clear();
}

void Http1Parser::feed(const char* data, std::size_t len) {
  if (failed_ || data == nullptr || len == 0) return;
  buf_.append(data, len);
  if (buf_.size() > kMaxHttpHeaderBytes && state_ == State::Headers) {
    fail();
    return;
  }
  process();
}

void Http1Parser::finish() {
  if (failed_) return;
  if (state_ == State::EofBody) {
    emit_current();
    state_ = State::Headers;
  } else if (state_ != State::Headers) {
    failed_ = true;
    buf_.clear();
  }
}

std::vector<Http1Message> Http1Parser::take_messages() {
  std::vector<Http1Message> out;
  out.swap(messages_);
  return out;
}

void Http1Parser::emit_current() {
  current_.body_truncated = current_.body_length > current_.body.size();
  messages_.push_back(std::move(current_));
  current_ = Http1Message();
  remaining_ = 0;
}

void Http1Parser::append_body(const char* data, std::size_t len) {
  if (data == nullptr || len == 0) return;
  current_.body_length += len;
  current_.total_bytes += len;
  if (current_.body.size() < kCaptureFieldLimitBytes) {
    const std::size_t room = kCaptureFieldLimitBytes - current_.body.size();
    current_.body.append(data, std::min(room, len));
  }
}

bool Http1Parser::parse_head(const std::string& block, Http1Message* out,
                             Framing* framing, std::uint64_t* content_length) {
  std::size_t line_end = block.find("\r\n");
  const std::string first = line_end == std::string::npos ? block : block.substr(0, line_end);
  if (first.empty()) return false;
  if (request_side_) {
    const std::size_t s1 = first.find(' ');
    if (s1 == std::string::npos) return false;
    const std::size_t s2 = first.find(' ', s1 + 1);
    if (s2 == std::string::npos) return false;
    out->method = first.substr(0, s1);
    out->target = first.substr(s1 + 1, s2 - s1 - 1);
    out->version = first.substr(s2 + 1);
    if (out->method.empty() || out->target.empty()) return false;
    for (unsigned char c : out->method) {
      if (!is_token_char(c)) return false;
    }
    if (out->version.rfind("HTTP/1.", 0) != 0) return false;
  } else {
    const std::size_t s1 = first.find(' ');
    if (s1 == std::string::npos) return false;
    out->version = first.substr(0, s1);
    if (out->version.rfind("HTTP/1.", 0) != 0) return false;
    const std::size_t s2 = first.find(' ', s1 + 1);
    const std::string status_text =
        first.substr(s1 + 1, s2 == std::string::npos ? std::string::npos : s2 - s1 - 1);
    if (status_text.size() != 3 || !std::isdigit(static_cast<unsigned char>(status_text[0])) ||
        !std::isdigit(static_cast<unsigned char>(status_text[1])) ||
        !std::isdigit(static_cast<unsigned char>(status_text[2]))) {
      return false;
    }
    out->status = std::stoi(status_text);
    if (out->status < 100 || out->status > 999) return false;
    if (s2 != std::string::npos) out->reason = first.substr(s2 + 1);
  }
  out->head = block;

  bool saw_length = false;
  std::uint64_t cl = 0;
  bool chunked = false;
  std::size_t pos = line_end == std::string::npos ? block.size() : line_end + 2;
  while (pos < block.size()) {
    const std::size_t next = block.find("\r\n", pos);
    const std::string line = next == std::string::npos
                                 ? block.substr(pos)
                                 : block.substr(pos, next - pos);
    pos = next == std::string::npos ? block.size() : next + 2;
    if (line.empty()) continue;
    const std::size_t colon = line.find(':');
    if (colon == std::string::npos || colon == 0) return false;
    HttpHeader header;
    header.name = line.substr(0, colon);
    for (unsigned char c : header.name) {
      if (!is_token_char(c)) return false;
    }
    header.value = trim(line.substr(colon + 1));
    out->headers.push_back(header);
    const std::string name = lower(header.name);
    if (name == "transfer-encoding" && contains_chunked(header.value)) chunked = true;
    if (name == "content-length") {
      std::uint64_t parsed = 0;
      if (!parse_u64_dec(header.value, &parsed)) return false;
      if (saw_length && parsed != cl) return false;
      saw_length = true;
      cl = parsed;
    }
  }

  if (request_side_) {
    if (chunked) {
      *framing = Framing::Chunked;
    } else if (saw_length && cl > 0) {
      *framing = Framing::Fixed;
      *content_length = cl;
    } else {
      *framing = Framing::None;
    }
  } else {
    const bool bodyless_status =
        (out->status >= 100 && out->status < 200) || out->status == 204 || out->status == 304;
    if (bodyless_status) {
      *framing = Framing::None;
    } else if (chunked) {
      *framing = Framing::Chunked;
    } else if (saw_length) {
      if (cl == 0) {
        *framing = Framing::None;
      } else {
        *framing = Framing::Fixed;
        *content_length = cl;
      }
    } else {
      *framing = Framing::Eof;
    }
  }
  return true;
}

void Http1Parser::process() {
  while (!failed_) {
    switch (state_) {
      case State::Headers: {
        if (buf_.empty()) return;
        const std::size_t header_end = buf_.find("\r\n\r\n");
        if (header_end == std::string::npos) {
          if (buf_.size() > kMaxHttpHeaderBytes) fail();
          return;
        }
        if (header_end > kMaxHttpHeaderBytes) {
          fail();
          return;
        }
        std::string block = buf_.substr(0, header_end);
        buf_.erase(0, header_end + 4);
        Http1Message msg;
        msg.is_request = request_side_;
        Framing framing = Framing::None;
        std::uint64_t content_length = 0;
        if (!parse_head(block, &msg, &framing, &content_length)) {
          fail();
          return;
        }
        msg.total_bytes = header_end + 4;
        current_ = std::move(msg);
        if (framing == Framing::None) {
          emit_current();
          state_ = State::Headers;
          continue;
        }
        if (framing == Framing::Fixed) {
          remaining_ = content_length;
          state_ = State::Body;
        } else if (framing == Framing::Chunked) {
          state_ = State::ChunkSize;
        } else {
          state_ = State::EofBody;
        }
        break;
      }
      case State::Body: {
        if (remaining_ == 0) {
          emit_current();
          state_ = State::Headers;
          break;
        }
        if (buf_.empty()) return;
        const std::size_t take = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining_, buf_.size()));
        append_body(buf_.data(), take);
        buf_.erase(0, take);
        remaining_ -= take;
        if (remaining_ == 0) {
          emit_current();
          state_ = State::Headers;
        }
        break;
      }
      case State::ChunkSize: {
        const std::size_t crlf = buf_.find("\r\n");
        if (crlf == std::string::npos) {
          if (buf_.size() > kMaxChunkLineBytes) fail();
          return;
        }
        std::string line = buf_.substr(0, crlf);
        const std::size_t semi = line.find(';');
        if (semi != std::string::npos) line = line.substr(0, semi);
        line = trim(line);
        if (line.empty()) {
          fail();
          return;
        }
        std::uint64_t size = 0;
        for (unsigned char c : line) {
          int digit = -1;
          if (c >= '0' && c <= '9') digit = c - '0';
          else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
          else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
          if (digit < 0 || size > (kMaxBodyBytes - static_cast<std::uint64_t>(digit)) / 16) {
            fail();
            return;
          }
          size = size * 16 + static_cast<std::uint64_t>(digit);
        }
        current_.total_bytes += crlf + 2;
        buf_.erase(0, crlf + 2);
        if (size == 0) {
          state_ = State::Trailer;
        } else {
          remaining_ = size;
          state_ = State::ChunkData;
        }
        break;
      }
      case State::ChunkData: {
        if (remaining_ == 0) {
          state_ = State::ChunkCrlf;
          break;
        }
        if (buf_.empty()) return;
        const std::size_t take = static_cast<std::size_t>(
            std::min<std::uint64_t>(remaining_, buf_.size()));
        append_body(buf_.data(), take);
        buf_.erase(0, take);
        remaining_ -= take;
        if (remaining_ == 0) state_ = State::ChunkCrlf;
        break;
      }
      case State::ChunkCrlf: {
        if (buf_.size() < 2) return;
        if (buf_[0] != '\r' || buf_[1] != '\n') {
          fail();
          return;
        }
        current_.total_bytes += 2;
        buf_.erase(0, 2);
        state_ = State::ChunkSize;
        break;
      }
      case State::Trailer: {
        if (buf_.size() >= 2 && buf_[0] == '\r' && buf_[1] == '\n') {
          current_.total_bytes += 2;
          buf_.erase(0, 2);
          emit_current();
          state_ = State::Headers;
          break;
        }
        const std::size_t end = buf_.find("\r\n\r\n");
        if (end == std::string::npos) {
          if (buf_.size() > kMaxHttpHeaderBytes) fail();
          return;
        }
        current_.total_bytes += end + 4;
        buf_.erase(0, end + 4);
        emit_current();
        state_ = State::Headers;
        break;
      }
      case State::EofBody: {
        if (!buf_.empty()) {
          append_body(buf_.data(), buf_.size());
          buf_.clear();
        }
        return;
      }
    }
  }
}

void TlsClientHelloParser::feed(const char* data, std::size_t len) {
  if (done() || data == nullptr || len == 0) return;
  raw_.append(data, len);
  if (raw_.size() + handshake_.size() > kMaxTlsHandshakeBytes + 5 * 1024) {
    status_ = Status::Failed;
    raw_.clear();
    handshake_.clear();
    return;
  }
  process();
}

void TlsClientHelloParser::finish() {
  if (!done()) {
    status_ = Status::Failed;
    raw_.clear();
    handshake_.clear();
  }
}

void TlsClientHelloParser::process() {
  while (!done()) {
    if (first_record_ && status_ == Status::NeedMore && raw_.size() >= 1) {
      if (static_cast<unsigned char>(raw_[0]) != 0x16) {
        status_ = Status::NotTls;
        return;
      }
      if (raw_.size() >= 2 && static_cast<unsigned char>(raw_[1]) != 0x03) {
        status_ = Status::NotTls;
        return;
      }
      if (raw_.size() >= 3) {
        const unsigned char minor = static_cast<unsigned char>(raw_[2]);
        if (minor > 0x04) {
          status_ = Status::NotTls;
          return;
        }
      }
    }
    if (raw_.size() < 5) return;
    const unsigned char type = static_cast<unsigned char>(raw_[0]);
    const unsigned char ver_major = static_cast<unsigned char>(raw_[1]);
    const unsigned char ver_minor = static_cast<unsigned char>(raw_[2]);
    if (type != 0x16 || ver_major != 0x03 || ver_minor > 0x04) {
      status_ = first_record_ ? Status::NotTls : Status::Failed;
      return;
    }
    const std::size_t record_len =
        (static_cast<std::size_t>(static_cast<unsigned char>(raw_[3])) << 8) |
        static_cast<unsigned char>(raw_[4]);
    if (record_len == 0 || record_len > kMaxTlsRecordPayload) {
      status_ = Status::Failed;
      return;
    }
    if (raw_.size() < 5 + record_len) return;
    handshake_.append(raw_.data() + 5, record_len);
    raw_.erase(0, 5 + record_len);
    first_record_ = false;
    if (handshake_.size() > kMaxTlsHandshakeBytes) {
      status_ = Status::Failed;
      return;
    }
    if (handshake_.size() >= 4) {
      if (static_cast<unsigned char>(handshake_[0]) != 0x01) {
        status_ = Status::Failed;
        return;
      }
      const std::size_t body_len =
          (static_cast<std::size_t>(static_cast<unsigned char>(handshake_[1])) << 16) |
          (static_cast<std::size_t>(static_cast<unsigned char>(handshake_[2])) << 8) |
          static_cast<unsigned char>(handshake_[3]);
      if (body_len > kMaxTlsClientHelloBytes) {
        status_ = Status::Failed;
        return;
      }
      if (handshake_.size() >= 4 + body_len) {
        const std::string body = handshake_.substr(4, body_len);
        if (!parse_client_hello(body)) {
          status_ = Status::Failed;
          return;
        }
        status_ = Status::Parsed;
        raw_.clear();
        handshake_.clear();
        return;
      }
    }
  }
}

bool TlsClientHelloParser::parse_client_hello(const std::string& body) {
  const std::size_t size = body.size();
  const unsigned char* p = reinterpret_cast<const unsigned char*>(body.data());
  std::size_t pos = 0;
  auto need = [&](std::size_t n) { return pos + n <= size; };
  if (!need(2 + 32 + 1)) return false;
  const std::uint16_t legacy_version = read_u16(body.data());
  pos = 2 + 32;
  const std::size_t session_len = p[pos++];
  if (!need(session_len) || !need(2)) return false;
  pos += session_len;
  const std::size_t cipher_len = read_u16(body.data() + pos);
  pos += 2;
  if (cipher_len == 0 || !need(cipher_len) || !need(1)) return false;
  pos += cipher_len;
  const std::size_t comp_len = p[pos++];
  if (!need(comp_len)) return false;
  pos += comp_len;

  std::uint16_t chosen_version = 0;
  if (need(2)) {
    const std::size_t ext_total = read_u16(body.data() + pos);
    pos += 2;
    if (!need(ext_total)) return false;
    const std::size_t ext_end = pos + ext_total;
    while (pos + 4 <= ext_end) {
      const std::uint16_t ext_type = read_u16(body.data() + pos);
      const std::size_t ext_len = read_u16(body.data() + pos + 2);
      pos += 4;
      if (pos + ext_len > ext_end) return false;
      const char* ext = body.data() + pos;
      pos += ext_len;
      if (ext_type == 0 && ext_len >= 2) {
        const std::size_t list_len = read_u16(ext);
        if (2 + list_len > ext_len) return false;
        std::size_t q = 2;
        while (q + 3 <= 2 + list_len) {
          const unsigned char name_type = static_cast<unsigned char>(ext[q]);
          const std::size_t name_len = read_u16(ext + q + 1);
          q += 3;
          if (q + name_len > 2 + list_len) return false;
          if (name_type == 0 && result_.sni.empty() && name_len > 0) {
            result_.sni.assign(ext + q, name_len);
          }
          q += name_len;
        }
        if (q != 2 + list_len) return false;
      } else if (ext_type == 16 && ext_len >= 2) {
        const std::size_t list_len = read_u16(ext);
        if (2 + list_len > ext_len) return false;
        std::size_t q = 2;
        while (q < 2 + list_len) {
          const std::size_t proto_len = static_cast<unsigned char>(ext[q++]);
          if (q + proto_len > 2 + list_len) return false;
          result_.alpn.emplace_back(ext + q, proto_len);
          q += proto_len;
        }
        if (q != 2 + list_len) return false;
      } else if (ext_type == 43 && ext_len >= 1) {
        const std::size_t list_len = static_cast<unsigned char>(ext[0]);
        if (1 + list_len > ext_len || (list_len % 2) != 0) return false;
        for (std::size_t q = 1; q + 2 <= 1 + list_len; q += 2) {
          const std::uint16_t v = read_u16(ext + q);
          if (v == 0x0304 || v == 0x0303 || v == 0x0302 || v == 0x0301 || v == 0x0300) {
            if (chosen_version == 0 || v > chosen_version) chosen_version = v;
          }
        }
      }
    }
    if (pos != ext_end) return false;
  } else if (pos != size) {
    return false;
  }
  result_.version = tls_version_name(chosen_version != 0 ? chosen_version : legacy_version);
  return true;
}

}  // namespace uvscope

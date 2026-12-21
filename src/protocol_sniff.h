#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "capture_store.h"

namespace uvscope {

struct HttpHeader {
  std::string name;
  std::string value;
};

struct Http1Message {
  bool is_request = false;
  std::string method;
  std::string target;
  std::string version;
  int status = 0;
  std::string reason;
  std::vector<HttpHeader> headers;
  // Retained body sample (up to kCaptureFieldLimitBytes). body_length is the
  // real number of decoded body bytes observed on the wire.
  std::string body;
  std::uint64_t body_length = 0;
  bool body_truncated = false;
  std::uint64_t total_bytes = 0;
  std::string head;
};

// Incremental HTTP/1.x parser for one direction of a byte stream. Handles
// arbitrary read fragmentation, pipelining/keep-alive, Content-Length and
// Transfer-Encoding: chunked bodies. Malformed input sets failed() and never
// throws; callers keep forwarding raw bytes regardless.
class Http1Parser {
 public:
  explicit Http1Parser(bool request_side);

  void feed(const char* data, std::size_t len);
  // Called on peer EOF. Completes an EOF-delimited response body if pending.
  void finish();
  std::vector<Http1Message> take_messages();
  bool failed() const { return failed_; }
  bool has_partial() const { return state_ != State::Headers || !buf_.empty(); }

 private:
  enum class State { Headers, Body, ChunkSize, ChunkData, ChunkCrlf, Trailer, EofBody };
  enum class Framing { None, Fixed, Chunked, Eof };

  void process();
  void fail();
  bool parse_head(const std::string& block, Http1Message* out, Framing* framing,
                  std::uint64_t* content_length);
  void emit_current();
  void append_body(const char* data, std::size_t len);

  bool request_side_ = false;
  bool failed_ = false;
  State state_ = State::Headers;
  std::string buf_;
  Http1Message current_;
  std::uint64_t remaining_ = 0;
  std::vector<Http1Message> messages_;
};

// Parses a TLS ClientHello without terminating TLS. The first byte must be a
// handshake record (0x16), and the ClientHello may be fragmented across TCP
// reads or multiple TLS handshake records.
class TlsClientHelloParser {
 public:
  enum class Status { NeedMore, Parsed, NotTls, Failed };

  struct Result {
    std::string sni;
    std::vector<std::string> alpn;
    std::string version;
  };

  void feed(const char* data, std::size_t len);
  void finish();
  Status status() const { return status_; }
  bool done() const { return status_ == Status::Parsed || status_ == Status::NotTls || status_ == Status::Failed; }
  const Result& result() const { return result_; }

 private:
  void process();
  bool parse_client_hello(const std::string& body);

  Status status_ = Status::NeedMore;
  std::string raw_;
  std::string handshake_;
  bool first_record_ = true;
  Result result_;
};

std::string tls_version_name(std::uint16_t version);
bool looks_like_http_method_prefix(const std::string& bytes);

// Classifies the first bytes of a forwarded stream. TLS starts with a
// handshake record (0x16); cleartext HTTP starts with a known method token.
enum class ForwardProtocol { NeedMore, Tls, Http, Mysql, Other };
ForwardProtocol classify_forward_prefix(const std::string& bytes);

enum class HttpPrefix { NeedMore, Http, Other };
HttpPrefix classify_http_method_prefix(const std::string& bytes);

// One completed request/response pair observed on a forwarded HTTP/1.x
// connection. Unpaired requests are discarded when the connection ends.
struct HttpExchange {
  Http1Message request;
  Http1Message response;
  std::int64_t started_ms = 0;
  std::int64_t duration_ms = 0;
  std::string started_at;
};

// FIFO request/response pairing for keep-alive and pipelined HTTP/1.x.
class Http1ExchangeTracker {
 public:
  void on_request(Http1Message message, std::int64_t now_ms,
                  std::string now_iso);
  void on_response(Http1Message message, std::int64_t now_ms);
  std::vector<HttpExchange> take_exchanges();
  std::size_t pending_requests() const { return pending_.size(); }
  void clear();

 private:
  struct Pending {
    Http1Message message;
    std::int64_t started_ms = 0;
    std::string started_at;
  };
  std::deque<Pending> pending_;
  std::vector<HttpExchange> exchanges_;
};

// Builds the plain-http capture draft for a paired exchange.
CaptureDraft build_http_capture_draft(const Http1Message& request,
                                      const Http1Message& response,
                                      const std::string& session_id,
                                      const std::string& fallback_host,
                                      std::int64_t started_ms,
                                      std::int64_t duration_ms,
                                      const std::string& started_at,
                                      const std::string& scheme = "http");

}  // namespace uvscope

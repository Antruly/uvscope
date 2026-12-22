#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace uvscope {

constexpr std::size_t kCaptureDefaultLimitBytes = 4 * 1024 * 1024;
constexpr std::size_t kCaptureMinLimitBytes = 64 * 1024;
constexpr std::size_t kCaptureMaxLimitBytes = 512 * 1024 * 1024;
constexpr std::size_t kCaptureFieldLimitBytes = 256 * 1024;
constexpr std::size_t kCaptureMaxEntries = 5000;
constexpr std::size_t kTrafficSampleBytes = 16 * 1024;
constexpr std::size_t kTrafficMaxEvents = 2000;
constexpr std::size_t kTrafficMaxBytes = 4 * 1024 * 1024;

// Binary-safe payload object used by listener events, traffic entries and
// capture bodies. `length` is the original byte count; `hex` is space-separated
// and `text` (valid UTF-8) or `base64` carries the retained sample.
nlohmann::json binary_json(const std::string& bytes, std::size_t max_sample);
nlohmann::json binary_json_sample(const std::string& sample, std::uint64_t original_length,
                                  std::size_t keep, bool pre_truncated);

struct CaptureDraft {
  std::string session_id;
  std::string category = "plain-http";
  std::string summary;
  nlohmann::json fields = nlohmann::json::object();
  std::string request_body;
  std::uint64_t request_body_length = 0;
  bool request_body_truncated = false;
  std::string response_body;
  std::uint64_t response_body_length = 0;
  bool response_body_truncated = false;
  bool truncated = false;
};

// Export form used by the capture download endpoint and the isolated IPC path.
struct CaptureExport {
  std::string body;
  std::string content_type;
  std::string filename;
  std::string error;
};

// Per-listener in-memory capture cache. Entries are evicted oldest-first when
// the serialized byte total exceeds the configured limit or the entry count
// exceeds the hard cap. The same serialized size is reported by the API.
class CaptureStore {
 public:
  explicit CaptureStore(std::size_t limit_bytes = kCaptureDefaultLimitBytes);

  void set_limit(std::size_t limit_bytes);
  std::size_t limit_bytes() const;

  // Add a protocol capture. Returns false only when the entry cannot be made
  // to fit inside the byte limit even after shrinking its body samples.
  bool add_http(const CaptureDraft& draft);
  // MySQL capture insertion (COM_QUERY/COM_STMT_PREPARE/COM_INIT_DB). Uses the
  // same common fields, byte limit and eviction policy as add_http.
  bool add_mysql(const CaptureDraft& draft);
  // Generic entry insertion (used by tests and future protocol phases).
  bool add(nlohmann::json& capture);

  nlohmann::json list(const std::string& category, const std::string& q,
                      int limit, int offset) const;
  bool get(const std::string& id, nlohmann::json* out) const;
  void clear();

  std::size_t count() const;
  std::size_t bytes() const;
  std::uint64_t first_seq() const;
  std::uint64_t next_seq() const;
  nlohmann::json categories() const;

  static std::string to_text(const nlohmann::json& capture);

 private:
  struct Entry {
    std::uint64_t seq = 0;
    std::string id;
    std::string category;
    nlohmann::json detail;
    nlohmann::json summary;
    std::string search;
    std::size_t bytes = 0;
  };

  static std::string search_text(const nlohmann::json& detail,
                                 const std::string& extra = std::string());
  void evict_locked();

  mutable std::mutex mutex_;
  std::deque<Entry> entries_;
  std::size_t limit_bytes_ = kCaptureDefaultLimitBytes;
  std::size_t total_bytes_ = 0;
  std::uint64_t next_seq_ = 1;
};

// Per-listener ring buffer of raw forwarded chunks.
class TrafficLog {
 public:
  TrafficLog();

  // Appends one chunk and returns the complete event object stored in the
  // ring: {seq, at, sessionId, direction, payload}.
  nlohmann::json add_event(const std::string& session_id,
                           const std::string& direction,
                           const std::string& bytes);
  std::uint64_t add(const std::string& session_id, const std::string& direction,
                    const std::string& bytes);
  nlohmann::json query(std::uint64_t after, int limit) const;
  void clear();

  std::uint64_t first_seq() const;
  std::uint64_t next_seq() const;

 private:
  struct Event {
    std::uint64_t seq = 0;
    nlohmann::json json;
    std::size_t bytes = 0;
  };

  mutable std::mutex mutex_;
  std::deque<Event> events_;
  std::size_t total_bytes_ = 0;
  std::uint64_t next_seq_ = 1;
};

// `format` is "json" (default) or "text". Builds the download body, content
// type and attachment filename for one capture object.
bool capture_export_data(const nlohmann::json& capture, const std::string& format,
                         CaptureExport* out);

}  // namespace uvscope

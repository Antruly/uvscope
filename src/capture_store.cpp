#include "capture_store.h"

#include <algorithm>
#include <cctype>

#include "util.h"

namespace uvscope {
namespace {

bool valid_utf8_printable(const std::string& value) {
  std::size_t i = 0;
  while (i < value.size()) {
    const unsigned char c = static_cast<unsigned char>(value[i]);
    if (c < 0x80) {
      if (c == '\r' || c == '\n' || c == '\t') {
        ++i;
        continue;
      }
      if (c < 0x20 || c == 0x7F) return false;
      ++i;
      continue;
    }
    std::size_t extra = 0;
    unsigned int cp = 0;
    if ((c & 0xE0) == 0xC0) {
      extra = 1;
      cp = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
      extra = 2;
      cp = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
      extra = 3;
      cp = c & 0x07;
    } else {
      return false;
    }
    if (i + extra >= value.size()) return false;
    for (std::size_t j = 1; j <= extra; ++j) {
      const unsigned char cc = static_cast<unsigned char>(value[i + j]);
      if ((cc & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cc & 0x3F);
    }
    if ((extra == 1 && cp < 0x80) || (extra == 2 && cp < 0x800) ||
        (extra == 3 && cp < 0x10000) || cp > 0x10FFFF ||
        (cp >= 0xD800 && cp <= 0xDFFF)) {
      return false;
    }
    i += extra + 1;
  }
  return true;
}

void append_lower(std::string& out, const std::string& value) {
  if (!value.empty()) {
    out.push_back('\n');
    for (unsigned char c : value) out.push_back(static_cast<char>(std::tolower(c)));
  }
}

void append_search_json(std::string& out, const nlohmann::json& value, int depth) {
  if (depth > 6) return;
  if (value.is_string()) {
    append_lower(out, value.get<std::string>());
  } else if (value.is_array()) {
    for (const auto& item : value) append_search_json(out, item, depth + 1);
  } else if (value.is_object()) {
    for (auto it = value.begin(); it != value.end(); ++it) {
      append_lower(out, it.key());
      append_search_json(out, it.value(), depth + 1);
    }
  }
}

}  // namespace

nlohmann::json binary_json_sample(const std::string& sample,
                                  std::uint64_t original_length,
                                  std::size_t keep, bool pre_truncated) {
  const std::size_t kept_size = std::min(sample.size(), keep);
  const std::string kept = sample.substr(0, kept_size);
  const bool printable = valid_utf8_printable(kept);
  nlohmann::json out;
  out["length"] = original_length;
  out["truncated"] = pre_truncated || kept_size < original_length;
  out["hex"] = hex_encode(kept, true);
  out["encoding"] = printable ? "utf8" : "base64";
  if (printable) {
    out["text"] = kept;
  } else {
    out["base64"] = base64_encode(kept);
  }
  return out;
}

nlohmann::json binary_json(const std::string& bytes, std::size_t max_sample) {
  const std::string sample = bytes.substr(0, std::min(bytes.size(), max_sample));
  return binary_json_sample(sample, bytes.size(), sample.size(), false);
}

CaptureStore::CaptureStore(std::size_t limit_bytes)
    : limit_bytes_(limit_bytes == 0 ? kCaptureDefaultLimitBytes : limit_bytes) {}

void CaptureStore::set_limit(std::size_t limit_bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  limit_bytes_ = limit_bytes == 0 ? kCaptureDefaultLimitBytes : limit_bytes;
  evict_locked();
}

std::size_t CaptureStore::limit_bytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return limit_bytes_;
}

std::string CaptureStore::search_text(const nlohmann::json& detail,
                                      const std::string& extra) {
  std::string out;
  append_lower(out, extra);
  if (detail.is_object()) {
    for (const char* key : {"summary", "url", "sql", "host", "path", "method",
                             "errorMessage", "command", "database"}) {
      if (detail.contains(key) && detail[key].is_string()) {
        append_lower(out, detail[key].get<std::string>());
      }
    }
    for (const char* key : {"requestHeaders", "responseHeaders"}) {
      if (detail.contains(key)) append_search_json(out, detail[key], 0);
    }
    for (const char* key : {"requestBody", "responseBody"}) {
      if (detail.contains(key)) append_search_json(out, detail[key], 0);
    }
    if (detail.contains("body")) append_search_json(out, detail["body"], 0);
    if (detail.contains("columns")) append_search_json(out, detail["columns"], 0);
  }
  return out;
}

void CaptureStore::evict_locked() {
  while (!entries_.empty() &&
         (entries_.size() > kCaptureMaxEntries || total_bytes_ > limit_bytes_)) {
    if (entries_.front().bytes <= total_bytes_) {
      total_bytes_ -= entries_.front().bytes;
    } else {
      total_bytes_ = 0;
    }
    entries_.pop_front();
  }
}

bool CaptureStore::add_http(const CaptureDraft& draft) {
  nlohmann::json fields = draft.fields.is_object() ? draft.fields : nlohmann::json::object();
  const std::uint64_t req_len = draft.request_body_length != 0
                                    ? draft.request_body_length
                                    : static_cast<std::uint64_t>(draft.request_body.size());
  const std::uint64_t resp_len = draft.response_body_length != 0
                                     ? draft.response_body_length
                                     : static_cast<std::uint64_t>(draft.response_body.size());
  std::uint64_t bytes = req_len + resp_len;
  if (fields.contains("bytes") && fields["bytes"].is_number_unsigned()) {
    bytes = fields["bytes"].get<std::uint64_t>();
  }
  fields.erase("id");
  fields.erase("seq");
  fields.erase("at");
  fields.erase("sessionId");
  fields.erase("category");
  fields.erase("summary");
  fields.erase("truncated");
  fields.erase("requestBody");
  fields.erase("responseBody");

  std::size_t keep = std::min(kCaptureFieldLimitBytes,
                              std::max(draft.request_body.size(), draft.response_body.size()));
  nlohmann::json detail;
  std::size_t serialized_size = 0;
  while (true) {
    nlohmann::json body_req = binary_json_sample(draft.request_body, req_len, keep,
                                                 draft.request_body_truncated);
    nlohmann::json body_resp = binary_json_sample(draft.response_body, resp_len, keep,
                                                  draft.response_body_truncated);
    const bool body_truncated = body_req.value("truncated", false) ||
                                body_resp.value("truncated", false);
    detail = nlohmann::json::object();
    detail["id"] = make_id();
    detail["seq"] = std::uint64_t{0};
    detail["at"] = now_iso8601();
    detail["sessionId"] = draft.session_id;
    detail["category"] = draft.category.empty() ? std::string("plain-http") : draft.category;
    detail["summary"] = draft.summary;
    detail["bytes"] = bytes;
    detail["truncated"] = draft.truncated || body_truncated;
    for (auto it = fields.begin(); it != fields.end(); ++it) detail[it.key()] = it.value();
    detail["requestBody"] = std::move(body_req);
    detail["responseBody"] = std::move(body_resp);
    serialized_size = detail.dump().size();
    if (serialized_size <= limit_bytes_) break;
    if (keep == 0) {
      // Headers/metadata alone exceed the byte limit; keep the invariant by
      // dropping the entry.
      return false;
    }
    keep /= 2;
  }

  std::uint64_t seq = 0;
  std::string id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    seq = next_seq_++;
    id = detail["id"].get<std::string>();
    detail["seq"] = seq;
    // Recompute after assigning the real sequence number.
    serialized_size = detail.dump().size();
    if (serialized_size > limit_bytes_) {
      return false;
    }
    Entry entry;
    entry.seq = seq;
    entry.id = id;
    entry.category = detail["category"].get<std::string>();
    entry.summary = detail;
    entry.detail = std::move(detail);
    entry.summary.erase("requestHeaders");
    entry.summary.erase("responseHeaders");
    entry.summary.erase("requestBody");
    entry.summary.erase("responseBody");
    entry.search = search_text(entry.detail, draft.request_body + "\n" + draft.response_body);
    entry.bytes = serialized_size;
    total_bytes_ += entry.bytes;
    entries_.push_back(std::move(entry));
    evict_locked();
  }
  return true;
}

bool CaptureStore::add_mysql(const CaptureDraft& draft) {
  nlohmann::json fields = draft.fields.is_object() ? draft.fields : nlohmann::json::object();
  std::uint64_t bytes = 0;
  if (fields.contains("bytes") && fields["bytes"].is_number_unsigned()) {
    bytes = fields["bytes"].get<std::uint64_t>();
  }
  fields.erase("bytes");
  fields.erase("id");
  fields.erase("seq");
  fields.erase("at");
  fields.erase("sessionId");
  fields.erase("category");
  fields.erase("summary");
  fields.erase("truncated");
  fields.erase("requestBody");
  fields.erase("responseBody");

  std::string sql;
  if (fields.contains("sql") && fields["sql"].is_string()) {
    sql = fields["sql"].get<std::string>();
  }
  std::size_t keep = sql.size();
  nlohmann::json detail;
  std::size_t serialized_size = 0;
  while (true) {
    detail = nlohmann::json::object();
    detail["id"] = make_id();
    detail["seq"] = std::uint64_t{0};
    detail["at"] = now_iso8601();
    detail["sessionId"] = draft.session_id;
    detail["category"] = draft.category.empty() ? std::string("plain-mysql") : draft.category;
    detail["summary"] = draft.summary;
    detail["bytes"] = bytes;
    detail["truncated"] = draft.truncated || keep < sql.size();
    for (auto it = fields.begin(); it != fields.end(); ++it) detail[it.key()] = it.value();
    if (!sql.empty() || fields.contains("sql")) detail["sql"] = sql.substr(0, keep);
    serialized_size = detail.dump().size();
    if (serialized_size <= limit_bytes_) break;
    if (keep == 0) return false;
    keep /= 2;
  }

  std::uint64_t seq = 0;
  std::string id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    seq = next_seq_++;
    id = detail["id"].get<std::string>();
    detail["seq"] = seq;
    serialized_size = detail.dump().size();
    if (serialized_size > limit_bytes_) return false;
    Entry entry;
    entry.seq = seq;
    entry.id = id;
    entry.category = detail["category"].get<std::string>();
    entry.summary = detail;
    entry.detail = std::move(detail);
    entry.summary.erase("requestHeaders");
    entry.summary.erase("responseHeaders");
    entry.summary.erase("requestBody");
    entry.summary.erase("responseBody");
    entry.search = search_text(entry.detail, sql);
    entry.bytes = serialized_size;
    total_bytes_ += entry.bytes;
    entries_.push_back(std::move(entry));
    evict_locked();
  }
  return true;
}

bool CaptureStore::add(nlohmann::json& capture) {
  if (!capture.is_object()) return false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    // Assign common fields under the store lock.
    if (!capture.contains("id") || !capture["id"].is_string()) {
      capture["id"] = make_id();
    }
    capture["seq"] = next_seq_++;
    if (!capture.contains("at") || !capture["at"].is_string()) {
      capture["at"] = now_iso8601();
    }
    if (!capture.contains("category") || !capture["category"].is_string()) {
      capture["category"] = "plain-http";
    }
    if (!capture.contains("truncated")) capture["truncated"] = false;
    std::string serialized = capture.dump();
    if (serialized.size() > limit_bytes_) {
      // Drop bodies and headers as a last resort, then check again.
      for (const char* key : {"requestBody", "responseBody", "body"}) {
        if (capture.contains(key)) {
          capture[key] = binary_json_sample(std::string(), 0, 0, true);
        }
      }
      capture["truncated"] = true;
      serialized = capture.dump();
      if (serialized.size() > limit_bytes_) return false;
    }
    Entry entry;
    entry.seq = capture["seq"].get<std::uint64_t>();
    entry.id = capture["id"].get<std::string>();
    entry.category = capture["category"].get<std::string>();
    entry.detail = capture;
    entry.summary = capture;
    entry.summary.erase("requestHeaders");
    entry.summary.erase("responseHeaders");
    entry.summary.erase("requestBody");
    entry.summary.erase("responseBody");
    entry.search = search_text(entry.detail);
    entry.bytes = serialized.size();
    total_bytes_ += entry.bytes;
    entries_.push_back(std::move(entry));
    evict_locked();
  }
  return true;
}

nlohmann::json CaptureStore::list(const std::string& category, const std::string& q,
                                  int limit, int offset) const {
  const int safe_limit = std::max(1, std::min(limit <= 0 ? 100 : limit, 500));
  const int safe_offset = std::max(0, offset);
  const std::string needle = lower(trim(q));
  const std::string category_f = trim(category);
  std::lock_guard<std::mutex> lock(mutex_);
  nlohmann::json captures = nlohmann::json::array();
  std::size_t total = 0;
  for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
    if (!category_f.empty() && it->category != category_f) continue;
    if (!needle.empty() && it->search.find(needle) == std::string::npos) continue;
    if (static_cast<int>(total) >= safe_offset &&
        static_cast<int>(captures.size()) < safe_limit) {
      captures.push_back(it->summary);
    }
    ++total;
  }
  nlohmann::json cats = {{"https", 0}, {"mysql-tls", 0}, {"plain-http", 0}, {"plain-mysql", 0}};
  for (const auto& entry : entries_) {
    if (cats.contains(entry.category)) cats[entry.category] = cats[entry.category].get<int>() + 1;
  }
  return {{"captures", captures},
          {"total", total},
          {"totalBytes", total_bytes_},
          {"limitBytes", limit_bytes_},
          {"categories", cats},
          {"firstSeq", entries_.empty() ? std::uint64_t{0} : entries_.front().seq},
          {"nextSeq", next_seq_ > 1 ? next_seq_ - 1 : std::uint64_t{0}}};
}

bool CaptureStore::get(const std::string& id, nlohmann::json* out) const {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& entry : entries_) {
    if (entry.id == id) {
      if (out) *out = entry.detail;
      return true;
    }
  }
  return false;
}

void CaptureStore::clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  entries_.clear();
  total_bytes_ = 0;
  next_seq_ = 1;
}

std::size_t CaptureStore::count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.size();
}

std::size_t CaptureStore::bytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return total_bytes_;
}

std::uint64_t CaptureStore::first_seq() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_.empty() ? 0 : entries_.front().seq;
}

std::uint64_t CaptureStore::next_seq() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return next_seq_ > 1 ? next_seq_ - 1 : 0;
}

nlohmann::json CaptureStore::categories() const {
  std::lock_guard<std::mutex> lock(mutex_);
  nlohmann::json cats = {{"https", 0}, {"mysql-tls", 0}, {"plain-http", 0}, {"plain-mysql", 0}};
  for (const auto& entry : entries_) {
    if (cats.contains(entry.category)) cats[entry.category] = cats[entry.category].get<int>() + 1;
  }
  return cats;
}

std::string CaptureStore::to_text(const nlohmann::json& capture) {
  std::string out;
  out += capture.value("summary", std::string("capture")) + "\n";
  out += "id: " + capture.value("id", std::string()) + "\n";
  out += "at: " + capture.value("at", std::string()) + "\n";
  out += "category: " + capture.value("category", std::string()) + "\n";
  out += "session: " + capture.value("sessionId", std::string()) + "\n";
  if (capture.contains("method")) out += "method: " + capture.value("method", std::string()) + "\n";
  if (capture.contains("url")) out += "url: " + capture.value("url", std::string()) + "\n";
  if (capture.contains("status")) out += "status: " + std::to_string(capture.value("status", 0)) + "\n";
  if (capture.contains("command")) out += "command: " + capture.value("command", std::string()) + "\n";
  if (capture.contains("database") && !capture.value("database", std::string()).empty()) {
    out += "database: " + capture.value("database", std::string()) + "\n";
  }
  if (capture.contains("sql")) out += "sql: " + capture.value("sql", std::string()) + "\n";
  if (capture.contains("ok")) out += std::string("ok: ") + (capture.value("ok", false) ? "true" : "false") + "\n";
  if (capture.contains("affectedRows")) {
    out += "affectedRows: " + std::to_string(capture.value("affectedRows", std::uint64_t{0})) + "\n";
  }
  if (capture.contains("lastInsertId")) {
    out += "lastInsertId: " + std::to_string(capture.value("lastInsertId", std::uint64_t{0})) + "\n";
  }
  if (capture.contains("warnings")) {
    out += "warnings: " + std::to_string(capture.value("warnings", 0)) + "\n";
  }
  if (capture.contains("errorCode")) {
    out += "errorCode: " + std::to_string(capture.value("errorCode", 0)) + "\n";
  }
  if (capture.contains("errorMessage") && !capture.value("errorMessage", std::string()).empty()) {
    out += "errorMessage: " + capture.value("errorMessage", std::string()) + "\n";
  }
  if (capture.contains("rowCount")) {
    out += "rowCount: " + std::to_string(capture.value("rowCount", std::uint64_t{0})) + "\n";
  }
  if (capture.contains("columnCount")) {
    out += "columnCount: " + std::to_string(capture.value("columnCount", 0)) + "\n";
  }
  if (capture.contains("columns") && capture["columns"].is_array()) {
    std::string joined;
    for (const auto& column : capture["columns"]) {
      if (!joined.empty()) joined += ", ";
      if (column.is_string()) joined += column.get<std::string>();
    }
    if (!joined.empty()) out += "columns: " + joined + "\n";
  }
  if (capture.contains("requestHeaders") && capture["requestHeaders"].is_array()) {
    out += "\n[request headers]\n";
    for (const auto& h : capture["requestHeaders"]) {
      out += h.value("name", std::string()) + ": " + h.value("value", std::string()) + "\n";
    }
  }
  auto append_body = [&out](const char* title, const nlohmann::json& body) {
    if (!body.is_object()) return;
    out += "\n[" + std::string(title) + "]\n";
    const std::string text = body.value("text", std::string());
    if (!text.empty()) out += text;
    else if (body.contains("base64")) out += "base64:" + body.value("base64", std::string());
    if (body.value("truncated", false)) out += "\n(truncated)";
    out += "\n";
  };
  append_body("request body", capture.value("requestBody", nlohmann::json::object()));
  if (capture.contains("responseHeaders") && capture["responseHeaders"].is_array()) {
    out += "\n[response headers]\n";
    for (const auto& h : capture["responseHeaders"]) {
      out += h.value("name", std::string()) + ": " + h.value("value", std::string()) + "\n";
    }
  }
  append_body("response body", capture.value("responseBody", nlohmann::json::object()));
  return out;
}

bool capture_export_data(const nlohmann::json& capture, const std::string& format,
                         CaptureExport* out) {
  if (out == nullptr) return false;
  *out = CaptureExport();
  const std::string fmt = lower(trim(format.empty() ? std::string("json") : format));
  if (fmt != "json" && fmt != "text") {
    out->error = "unsupported capture export format";
    return false;
  }
  auto safe_part = [](const std::string& value) {
    std::string result;
    for (unsigned char c : value) {
      if (std::isalnum(c) || c == '-' || c == '_' || c == '.') {
        result.push_back(static_cast<char>(c));
      } else {
        result.push_back('_');
      }
    }
    return result;
  };
  const std::string category = capture.value("category", std::string("capture"));
  const std::string id = capture.value("id", std::string());
  if (fmt == "text") {
    out->body = CaptureStore::to_text(capture);
    out->content_type = "text/plain; charset=utf-8";
    out->filename = "uvscope-capture-" + safe_part(category) + "-" + safe_part(id) + ".txt";
    return true;
  }
  out->body = capture.dump(2);
  out->body.push_back('\n');
  out->content_type = "application/json; charset=utf-8";
  out->filename = "uvscope-capture-" + safe_part(category) + "-" + safe_part(id) + ".json";
  return true;
}

TrafficLog::TrafficLog() = default;

nlohmann::json TrafficLog::add_event(const std::string& session_id,
                                     const std::string& direction,
                                     const std::string& bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  const std::uint64_t seq = next_seq_++;
  nlohmann::json event = {{"seq", seq},
                          {"at", now_iso8601()},
                          {"sessionId", session_id},
                          {"direction", direction},
                          {"payload", binary_json(bytes, kTrafficSampleBytes)}};
  const std::string serialized = event.dump();
  total_bytes_ += serialized.size();
  events_.push_back({seq, event, serialized.size()});
  while (events_.size() > kTrafficMaxEvents || total_bytes_ > kTrafficMaxBytes) {
    if (events_.front().bytes <= total_bytes_) total_bytes_ -= events_.front().bytes;
    else total_bytes_ = 0;
    events_.pop_front();
  }
  return event;
}

std::uint64_t TrafficLog::add(const std::string& session_id,
                              const std::string& direction,
                              const std::string& bytes) {
  const auto event = add_event(session_id, direction, bytes);
  return event.value("seq", std::uint64_t{0});
}

nlohmann::json TrafficLog::query(std::uint64_t after, int limit) const {
  const int safe_limit = std::max(1, std::min(limit <= 0 ? 200 : limit, 500));
  std::lock_guard<std::mutex> lock(mutex_);
  nlohmann::json events = nlohmann::json::array();
  for (const auto& event : events_) {
    if (event.seq <= after) continue;
    events.push_back(event.json);
    if (static_cast<int>(events.size()) >= safe_limit) break;
  }
  return {{"events", events},
          {"firstSeq", events_.empty() ? std::uint64_t{0} : events_.front().seq},
          {"nextSeq", next_seq_ > 1 ? next_seq_ - 1 : std::uint64_t{0}}};
}

void TrafficLog::clear() {
  std::lock_guard<std::mutex> lock(mutex_);
  events_.clear();
  total_bytes_ = 0;
  next_seq_ = 1;
}

std::uint64_t TrafficLog::first_seq() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return events_.empty() ? 0 : events_.front().seq;
}

std::uint64_t TrafficLog::next_seq() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return next_seq_ > 1 ? next_seq_ - 1 : 0;
}

}  // namespace uvscope

#include "traffic_hub.h"

#include <algorithm>
#include <utility>

namespace uvscope {

void TrafficHub::subscribe(const std::string& listener_id, const void* conn,
                           std::uint64_t last_sent_seq, SendFn send,
                           CloseFn close) {
  if (!conn) return;
  auto entry = std::make_shared<Entry>();
  entry->conn = conn;
  entry->send = std::move(send);
  entry->close = std::move(close);
  entry->last_sent_seq = last_sent_seq;
  std::lock_guard<std::mutex> lock(mutex_);
  entries_[listener_id].push_back(std::move(entry));
}

void TrafficHub::unsubscribe(const void* conn) {
  if (!conn) return;
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto it = entries_.begin(); it != entries_.end();) {
    auto& list = it->second;
    list.erase(std::remove_if(list.begin(), list.end(),
                              [conn](const std::shared_ptr<Entry>& entry) {
                                return entry->conn == conn;
                              }),
               list.end());
    if (list.empty()) {
      it = entries_.erase(it);
    } else {
      ++it;
    }
  }
}

void TrafficHub::publish(const std::string& listener_id,
                         const nlohmann::json& message) {
  if (!message.is_object()) return;
  const std::string type = message.value("type", std::string());
  if (type == "cleared") {
    std::vector<std::shared_ptr<Entry>> entries;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const auto it = entries_.find(listener_id);
      if (it == entries_.end()) return;
      entries = it->second;
    }
    const std::string payload = R"({"type":"cleared"})";
    for (const auto& entry : entries) {
      entry->last_sent_seq = 0;
      if (entry->send) entry->send(payload);
    }
    return;
  }
  if (type != "traffic") return;
  const auto event = message.value("event", nlohmann::json());
  if (!event.is_object()) return;
  const std::uint64_t seq = event.value("seq", std::uint64_t{0});
  const std::string payload = message.dump();
  std::vector<std::shared_ptr<Entry>> entries;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(listener_id);
    if (it == entries_.end()) return;
    entries = it->second;
  }
  for (const auto& entry : entries) {
    if (seq != 0 && seq <= entry->last_sent_seq) continue;
    if (entry->send) entry->send(payload);
    if (seq > entry->last_sent_seq) entry->last_sent_seq = seq;
  }
}

void TrafficHub::close_listener(const std::string& listener_id,
                                const std::string& reason) {
  std::vector<std::shared_ptr<Entry>> entries;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = entries_.find(listener_id);
    if (it == entries_.end()) return;
    entries = std::move(it->second);
    entries_.erase(it);
  }
  const std::string payload =
      nlohmann::json({{"type", "closed"}, {"reason", reason}}).dump();
  for (const auto& entry : entries) {
    if (entry->send) entry->send(payload);
    if (entry->close) entry->close(reason);
  }
}

}  // namespace uvscope

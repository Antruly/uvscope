#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace uvscope {

// Tracks WebSocket subscribers per listener for live traffic streaming.
// Publishing/subscribing is expected to happen on the application main loop,
// which owns all connection sends; map bookkeeping is mutex-protected so
// close/unsubscribe from route handlers stays safe.
class TrafficHub {
 public:
  using SendFn = std::function<void(const std::string&)>;
  using CloseFn = std::function<void(const std::string&)>;

  void subscribe(const std::string& listener_id, const void* conn,
                 std::uint64_t last_sent_seq, SendFn send, CloseFn close);
  void unsubscribe(const void* conn);
  void publish(const std::string& listener_id, const nlohmann::json& message);
  void close_listener(const std::string& listener_id, const std::string& reason);

 private:
  struct Entry {
    const void* conn = nullptr;
    SendFn send;
    CloseFn close;
    std::uint64_t last_sent_seq = 0;
  };

  mutable std::mutex mutex_;
  std::map<std::string, std::vector<std::shared_ptr<Entry>>> entries_;
};

}  // namespace uvscope

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace uvscope {
namespace transparent {

// One redirected connection: what the application asked for. Keyed by the
// application's local port, which survives the redirect unchanged, so the
// relay can recover the destination from the accepted socket's peer port.
struct Flow {
  unsigned char dst[16]{};
  std::uint16_t port = 0;
  std::int64_t created_ms = 0;
};

class FlowTable {
 public:
  void add(std::uint16_t app_port, const Flow& flow) {
    std::lock_guard<std::mutex> lock(mutex_);
    flows_[app_port] = flow;
  }

  bool find(std::uint16_t app_port, Flow* out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = flows_.find(app_port);
    if (it == flows_.end()) return false;
    *out = it->second;
    return true;
  }

  void erase(std::uint16_t app_port) {
    std::lock_guard<std::mutex> lock(mutex_);
    flows_.erase(app_port);
  }

  // Bounded growth: drop entries older than max_age_ms, then clear if the
  // table is still above the cap (a missed close must not leak forever).
  void sweep(std::int64_t now_ms, std::int64_t max_age_ms,
             std::size_t max_entries) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (flows_.size() <= max_entries) return;
    for (auto it = flows_.begin(); it != flows_.end();) {
      if (now_ms - it->second.created_ms > max_age_ms) {
        it = flows_.erase(it);
      } else {
        ++it;
      }
    }
    if (flows_.size() > max_entries) flows_.clear();
  }

 private:
  mutable std::mutex mutex_;
  std::unordered_map<std::uint16_t, Flow> flows_;
};

}  // namespace transparent
}  // namespace uvscope

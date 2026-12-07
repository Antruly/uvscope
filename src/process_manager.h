#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

namespace uvscope {

// Cross-platform process sampler for the desktop Task manager. The first
// snapshot reports 0% CPU; subsequent calls derive usage from the delta.
class ProcessManager {
 public:
  nlohmann::json snapshot(std::string* error);
  bool kill(int pid, bool force, std::string* error, std::string* code);

 private:
  struct Sample {
    std::uint64_t cpu_ticks = 0;
    std::chrono::steady_clock::time_point at;
  };

  std::mutex mutex_;
  std::map<int, Sample> previous_;
};

}  // namespace uvscope

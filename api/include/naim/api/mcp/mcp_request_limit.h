#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace naim::controller {

// Counts the active requests of each name, for example of an access key.
class McpRequestLimit final {
 public:
  // The request leaves at the end of its place.
  using Place = std::unique_ptr<void, std::function<void(void*)>>;

  explicit McpRequestLimit(std::size_t limit);

  // nullptr: too many requests of this name are active.
  Place Enter(const std::string& name);

 private:
  void Leave(const std::string& name);

  const std::size_t limit_;
  std::mutex mutex_;
  std::map<std::string, std::size_t> active_;
};

}  // namespace naim::controller

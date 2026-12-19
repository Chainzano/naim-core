#pragma once

#include <memory>
#include <mutex>
#include <string>

namespace naim::controller {

// One change of the desired state of a plane at a time in this process. Hold
// it from the read of the state to the save, so that no other change is lost.
// The same thread can take it again.
class PlaneStateLock final {
 public:
  PlaneStateLock(const std::string& db_path, const std::string& plane_name);

 private:
  static std::shared_ptr<std::recursive_mutex> MutexOf(const std::string& db_path,
                                                       const std::string& plane_name);

  std::shared_ptr<std::recursive_mutex> mutex_;
  std::unique_lock<std::recursive_mutex> lock_;
};

}  // namespace naim::controller

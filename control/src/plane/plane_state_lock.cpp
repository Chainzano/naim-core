#include "naim/control/plane/plane_state_lock.h"

#include <map>
#include <utility>

namespace naim::controller {

PlaneStateLock::PlaneStateLock(const std::string& db_path, const std::string& plane_name)
    : mutex_(MutexOf(db_path, plane_name)), lock_(*mutex_) {}

std::shared_ptr<std::recursive_mutex> PlaneStateLock::MutexOf(const std::string& db_path,
                                                              const std::string& plane_name) {
  static std::mutex guard;
  static std::map<std::pair<std::string, std::string>, std::weak_ptr<std::recursive_mutex>>
      mutexes;
  const std::lock_guard lock(guard);
  // A mutex that no change holds or waits for is not necessary.
  std::erase_if(mutexes, [](const auto& entry) { return entry.second.expired(); });
  auto& entry = mutexes[{db_path, plane_name}];
  auto mutex = entry.lock();
  if (mutex == nullptr) {
    mutex = std::make_shared<std::recursive_mutex>();
    entry = mutex;
  }
  return mutex;
}

}  // namespace naim::controller

#pragma once

#include <map>
#include <mutex>
#include <set>

namespace naim::hostd {

// CPU verification and publication outlive their execution containers.
// Keep those assignments renewable while actual worker code owns the work.
class TrainingAssignmentActivity final {
public:
  explicit TrainingAssignmentActivity(int id) : id_(id) {
    const std::lock_guard lock(Mutex());
    ++Counts()[id_];
  }
  ~TrainingAssignmentActivity() {
    const std::lock_guard lock(Mutex());
    if (--Counts().at(id_) == 0)
      Counts().erase(id_);
  }
  TrainingAssignmentActivity(const TrainingAssignmentActivity &) = delete;
  TrainingAssignmentActivity &
  operator=(const TrainingAssignmentActivity &) = delete;

  static std::set<int> Active() {
    const std::lock_guard lock(Mutex());
    std::set<int> ids;
    for (const auto &[id, count] : Counts())
      ids.insert(id);
    return ids;
  }

private:
  static std::mutex &Mutex() {
    static std::mutex value;
    return value;
  }
  static std::map<int, int> &Counts() {
    static std::map<int, int> value;
    return value;
  }
  int id_;
};

} // namespace naim::hostd

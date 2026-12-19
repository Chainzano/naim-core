#include "naim/host/agent/stoppable_wait.h"

#include <condition_variable>
#include <mutex>

namespace naim::hostd {

bool StoppableWait::For(std::stop_token stop, const std::chrono::milliseconds time) {
  std::mutex mutex;
  std::unique_lock lock(mutex);
  std::condition_variable_any wake;
  wake.wait_for(lock, stop, time, [] { return false; });
  return !stop.stop_requested();
}

}  // namespace naim::hostd

#include "naim/execution/detail/task_file_descriptor.h"

#if !defined(_WIN32)
#include <unistd.h>
#include <utility>

namespace naim::execution::detail {

TaskFileDescriptor::TaskFileDescriptor(int descriptor) : value(descriptor) {}

TaskFileDescriptor::~TaskFileDescriptor() {
  if (value >= 0)
    ::close(value);
}

TaskFileDescriptor::TaskFileDescriptor(TaskFileDescriptor &&other) noexcept
    : value(std::exchange(other.value, -1)) {}

TaskFileDescriptor &
TaskFileDescriptor::operator=(TaskFileDescriptor &&other) noexcept {
  if (this != &other) {
    if (value >= 0)
      ::close(value);
    value = std::exchange(other.value, -1);
  }
  return *this;
}

} // namespace naim::execution::detail
#endif

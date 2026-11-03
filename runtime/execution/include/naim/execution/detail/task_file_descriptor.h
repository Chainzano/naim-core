#pragma once

#if !defined(_WIN32)
namespace naim::execution::detail {

struct TaskFileDescriptor {
  int value = -1;
  TaskFileDescriptor() = default;
  explicit TaskFileDescriptor(int descriptor);
  ~TaskFileDescriptor();
  TaskFileDescriptor(TaskFileDescriptor &&other) noexcept;
  TaskFileDescriptor &operator=(TaskFileDescriptor &&other) noexcept;
};

} // namespace naim::execution::detail
#endif

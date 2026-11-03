#include "naim/execution/process_output_log.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#if defined(_WIN32)
#include "naim/execution/task_files.h"
#endif

namespace naim::execution {
namespace {
void validate_capacity(std::uint64_t capacity) {
  if (capacity == 0 || capacity > std::numeric_limits<std::size_t>::max() ||
      capacity > static_cast<std::uint64_t>(
                     std::numeric_limits<std::streamoff>::max()))
    throw std::invalid_argument("Invalid process output capacity");
}
} // namespace

ProcessOutputLog::ProcessOutputLog(const std::filesystem::path &path,
                                   std::uint64_t capacity)
    : capacity_(capacity) {
  validate_capacity(capacity);
#if defined(_WIN32)
  TaskFile::write(path.parent_path(), path.filename(), "", {});
#endif
  file_.exceptions(std::ios::badbit | std::ios::failbit);
  file_.open(path,
             std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
#if !defined(_WIN32)
  std::filesystem::permissions(path, std::filesystem::perms::owner_read |
                                         std::filesystem::perms::owner_write);
#endif
}

ProcessOutputLog::ProcessOutputLog(const std::filesystem::path &path,
                                   std::uint64_t capacity,
                                   std::uint64_t completed_end)
    : capacity_(capacity), end_(completed_end) {
  validate_capacity(capacity);
  if (std::filesystem::file_size(path) != std::min(capacity, completed_end))
    throw std::runtime_error("Completed process output size changed");
  file_.exceptions(std::ios::badbit | std::ios::failbit);
  file_.open(path, std::ios::binary | std::ios::in);
}

void ProcessOutputLog::Append(std::string_view bytes) {
  std::lock_guard lock(mutex_);
  if (!healthy_)
    throw std::runtime_error("Process output storage is unavailable");
  if (bytes.empty())
    return;
  if (bytes.size() > std::numeric_limits<std::uint64_t>::max() - end_)
    throw std::overflow_error("Process output offset overflow");
  const auto new_end = end_ + bytes.size();
  auto start = end_;
  if (bytes.size() > capacity_) {
    bytes.remove_prefix(bytes.size() - static_cast<std::size_t>(capacity_));
    start = new_end - capacity_;
  }
  try {
    while (!bytes.empty()) {
      const auto position = start % capacity_;
      const auto count = static_cast<std::size_t>(
          std::min<std::uint64_t>(bytes.size(), capacity_ - position));
      file_.seekp(static_cast<std::streamoff>(position));
      file_.write(bytes.data(), static_cast<std::streamsize>(count));
      bytes.remove_prefix(count);
      start += count;
    }
    file_.flush();
  } catch (...) {
    // A partial overwrite can invalidate retained bytes. Do not return them
    // under an old successful cursor after a storage failure.
    healthy_ = false;
    throw;
  }
  end_ = new_end;
}

ProcessOutputSlice ProcessOutputLog::Read(std::uint64_t offset,
                                          std::size_t count) {
  std::lock_guard lock(mutex_);
  if (!healthy_)
    throw std::runtime_error("Process output storage is unavailable");
  const auto first = end_ > capacity_ ? end_ - capacity_ : 0;
  if (offset > end_)
    throw std::invalid_argument("Process output cursor is ahead of the log");
  ProcessOutputSlice result;
  result.first_offset = first;
  result.end_offset = end_;
  result.expired = offset < first;
  offset = std::max(offset, first);
  const auto size =
      static_cast<std::size_t>(std::min<std::uint64_t>(count, end_ - offset));
  result.bytes.resize(size);
  result.next_offset = offset + size;
  std::size_t copied = 0;
  while (copied < size) {
    const auto position = offset % capacity_;
    const auto part = static_cast<std::size_t>(
        std::min<std::uint64_t>(size - copied, capacity_ - position));
    file_.seekg(static_cast<std::streamoff>(position));
    file_.read(result.bytes.data() + copied,
               static_cast<std::streamsize>(part));
    copied += part;
    offset += part;
  }
  return result;
}

std::uint64_t ProcessOutputLog::EndOffset() const {
  std::lock_guard lock(mutex_);
  return end_;
}

std::uint64_t ProcessOutputLog::FirstOffset() const {
  std::lock_guard lock(mutex_);
  return end_ > capacity_ ? end_ - capacity_ : 0;
}

} // namespace naim::execution

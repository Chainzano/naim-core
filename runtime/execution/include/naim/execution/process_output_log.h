#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>

namespace naim::execution {

struct ProcessOutputSlice {
  std::uint64_t first_offset = 0;
  std::uint64_t next_offset = 0;
  std::uint64_t end_offset = 0;
  bool expired = false;
  std::string bytes;
};

// A bounded disk log with logical byte offsets. An expired range is explicit;
// output retention does not change the lifetime of the observed process.
class ProcessOutputLog final {
public:
  ProcessOutputLog(const std::filesystem::path &path, std::uint64_t capacity);
  // Reopen only an owner-verified, completed archive. A live/crashed ring
  // cannot be recovered from a possibly stale end offset.
  ProcessOutputLog(const std::filesystem::path &path, std::uint64_t capacity,
                   std::uint64_t completed_end);
  ProcessOutputLog(const ProcessOutputLog &) = delete;
  ProcessOutputLog &operator=(const ProcessOutputLog &) = delete;

  void Append(std::string_view bytes);
  ProcessOutputSlice Read(std::uint64_t offset, std::size_t count);
  std::uint64_t EndOffset() const;
  std::uint64_t FirstOffset() const;

private:
  const std::uint64_t capacity_;
  mutable std::mutex mutex_;
  std::fstream file_;
  std::uint64_t end_ = 0;
  bool healthy_ = true;
};

} // namespace naim::execution

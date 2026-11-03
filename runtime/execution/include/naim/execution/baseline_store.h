#pragma once
#include "naim/execution/task_files.h"
#include <mutex>
#include <optional>

namespace naim::execution {
struct BaselineStoragePolicy {
  std::uintmax_t file_bytes = 512ULL * 1024 * 1024;
  std::uintmax_t compressed_bytes =
      2ULL * 1024 * 1024 * 1024 + 64ULL * 1024 * 1024;
  std::uintmax_t reserve_bytes = 256ULL * 1024 * 1024;
  std::stop_token cancellation;
};
// Head-private starting versions. Capture runs before task publication. The
// owner serializes preparation; no process receives this folder as a mount.
// Content keys do not grant read authority. The caller checks the task grant
// and selects keys from its own source manifest before reading a baseline.
class BaselineStore final {
public:
  BaselineStore(std::filesystem::path folder,
                BaselineStoragePolicy policy = {});
  void Capture(const TaskFile &file, const std::string &sha256,
               std::uintmax_t size);
  std::string Read(const std::string &sha256, std::uintmax_t size,
                   std::uintmax_t view_limit);
  std::uintmax_t StoredBytes();

private:
  std::filesystem::path folder_;
  BaselineStoragePolicy policy_;
  std::mutex mutex_;
  std::optional<std::uintmax_t> stored_;
  std::string read(const std::string &sha256, std::uintmax_t size,
                   std::uintmax_t view_limit, bool retain);
  std::uintmax_t stored_bytes();
};
} // namespace naim::execution

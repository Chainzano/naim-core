#pragma once
#include "naim/execution/json.h"
#include "naim/execution/workspace_files.h"
#include <memory>

namespace naim::execution {
struct ReviewedFileLimits {
  std::size_t file_bytes = 8 * 1024 * 1024;
  std::size_t storage_bytes = 64 * 1024 * 1024;
  std::size_t records = 4096;
};
// Head checks current source read authority before Prepare and original-source
// write authority before Apply. A review ID is an identity, not authorization.
// Check closes a delayed, unseen apply; it never starts a new file write.
class ReviewedFileChanges final {
public:
  ReviewedFileChanges(std::filesystem::path source,
                      std::filesystem::path private_state,
                      std::string principal, std::string binding,
                      TaskFilePolicy policy, ReviewedFileLimits limits = {});
  ~ReviewedFileChanges();
  ReviewedFileChanges(const ReviewedFileChanges &) = delete;
  ReviewedFileChanges &operator=(const ReviewedFileChanges &) = delete;
  FileVersion Read(const std::filesystem::path &path);
  Json Prepare(const std::filesystem::path &path,
               const FileVersion &expected_source, const FileVersion &target);
  Json Apply(const std::string &review_id);
  Json Check(const std::string &review_id);

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace naim::execution

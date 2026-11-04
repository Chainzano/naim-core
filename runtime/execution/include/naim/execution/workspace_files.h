#pragma once

#include "naim/execution/code_buffer.h"
#include "naim/execution/json.h"
#include "naim/execution/task_files.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string_view>

namespace naim::execution {
struct WorkspaceFileLimits {
  std::uintmax_t file_bytes = 64ULL * 1024 * 1024;
  std::uintmax_t checkpoint_bytes = 512ULL * 1024 * 1024;
  std::uintmax_t transfer_bytes = 512ULL * 1024 * 1024;
  // Active snapshots/uploads only. Final IDs stay in the save journal.
  std::size_t transfer_records = 128;
  std::size_t transfer_chunk_bytes = 256 * 1024;
};
struct FileUploadRequest {
  std::string operation_id, expected_revision, sha256;
  std::uint64_t size = 0;
  bool exists = true;
  std::optional<unsigned> permissions{};
};
struct FileTransferInfo {
  std::string id, path, revision, sha256, source_id;
  std::uint64_t size = 0, received = 0;
  bool exists = true, upload = false, closed = false;
  std::optional<unsigned> permissions{};
};
struct FileTransferPart {
  FileTransferInfo transfer;
  std::uint64_t offset = 0;
  std::string bytes;
};
enum class FileTransferSource { Current, Checkpoint, Receipt };
struct FileSaveReceipt {
  std::string operation_id;
  FileSaveEffect effect = FileSaveEffect::Unknown;
  std::optional<FileVersion> readback;
  bool execution_finished = true;
  std::string error;
  std::string resource_id;
};

// Head constructs this owner after it checks the principal's workspace grant.
// No request field can select the private state folder or change file policy.
// Calls from different instances use a shared SQLite lock. External editors
// are detected by optimistic content versions; they do not share this lock.
class WorkspaceFiles final {
public:
  WorkspaceFiles(std::filesystem::path root,
                 std::filesystem::path private_state, std::string principal,
                 TaskFilePolicy policy, WorkspaceFileLimits limits = {});
  ~WorkspaceFiles();
  WorkspaceFiles(const WorkspaceFiles &) = delete;
  WorkspaceFiles &operator=(const WorkspaceFiles &) = delete;
  FileVersion Read(const std::filesystem::path &relative);
  FileSaveReceipt Save(const std::filesystem::path &relative,
                       const FileSaveRequest &request);
  FileSaveReceipt Receipt(const std::string &operation_id);
  // Closes an unseen operation ID. A delayed request with that ID cannot write.
  // An already started save is observed under the same execution lock.
  FileSaveReceipt Abandon(const std::filesystem::path &relative,
                          const FileSaveRequest &request);
  FileVersion Checkpoint(const std::string &operation_id);
  // Live, keyset-paged metadata only. The cursor binds this exact resource.
  Json Checkpoints(const std::filesystem::path &relative,
                   const std::string &cursor = {}, std::size_t count = 32);
  Json StoragePolicy();
  FileTransferInfo BeginDownload(const std::string &transfer_id,
                                 FileTransferSource source,
                                 const std::string &resource);
  FileTransferPart Download(const std::string &transfer_id,
                            std::uint64_t offset, std::size_t count);
  void ReleaseDownload(const std::string &transfer_id);
  FileTransferInfo BeginUpload(const std::filesystem::path &relative,
                               const FileUploadRequest &request);
  FileTransferInfo Upload(const std::string &transfer_id, std::uint64_t offset,
                          std::string_view bytes);
  FileSaveReceipt CommitUpload(const std::string &transfer_id);
  FileSaveReceipt AbortUpload(const std::string &transfer_id);
  FileSaveReceipt AbortUpload(const std::filesystem::path &relative,
                              const FileUploadRequest &request);
  const WorkspaceFileLimits &Limits() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace naim::execution

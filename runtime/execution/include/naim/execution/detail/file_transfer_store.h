#pragma once
#include "naim/execution/workspace_files.h"
#include <sqlite3.h>

namespace naim::execution::detail {
// Borrowed private database. Every call requires the WorkspaceFiles process
// lock and instance lock. No transfer changes a project file on its own.
class FileTransferStore final {
public:
  FileTransferStore(sqlite3 *database, std::string scope,
                    WorkspaceFileLimits limits);
  FileTransferStore(const FileTransferStore &) = delete;
  FileTransferStore &operator=(const FileTransferStore &) = delete;
  FileTransferInfo StageRead(const std::string &id, const std::string &path,
                             const FileVersion &source,
                             const std::string &source_id);
  FileTransferInfo StageWrite(const std::string &path,
                              const FileUploadRequest &request);
  void ValidateUpload(const FileUploadRequest &request);
  std::optional<FileTransferInfo> CheckUpload(const std::string &path,
                                              const FileUploadRequest &request);
  std::optional<FileTransferInfo> Find(const std::string &id);
  FileTransferPart Read(const std::string &id, std::uint64_t offset,
                        std::size_t count);
  FileTransferInfo Append(const std::string &id, std::uint64_t offset,
                          std::string_view bytes);
  FileSaveRequest Ready(const std::string &id);
  // Returns false for a closed upload. Mismatched immutable intents fail.
  bool AdmitSave(const std::string &path, const FileSaveRequest &request);
  void Close(const std::string &id);
  void CloseUpload(const std::string &id);
  void ValidateSaved(const FileTransferInfo &info, const std::string &path,
                     const FileSaveRequest &request);

private:
  void Capacity(std::uint64_t charge);
  sqlite3 *database_;
  std::string scope_;
  WorkspaceFileLimits limits_;
};
std::string file_content_sha256(std::string_view bytes);
} // namespace naim::execution::detail

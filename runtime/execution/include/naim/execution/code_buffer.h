#pragma once

#include <optional>
#include <set>
#include <string>

namespace naim::execution {
struct FileVersion {
  std::string revision;
  std::string bytes;
  bool exists = true;
  std::optional<unsigned> permissions{};
  bool operator==(const FileVersion &) const = default;
};
struct FileSaveRequest {
  std::string operation_id;
  std::string expected_revision;
  std::string bytes;
  bool exists = true;
  std::optional<unsigned> permissions{};
};
enum class FileSaveEffect { Applied, NotApplied, Unknown };
enum class FileSaveState { Idle, Saving, Unknown };
struct CodeBufferState {
  FileVersion baseline;
  std::string bytes;
  bool exists = true;
  std::optional<FileVersion> remote;
  std::optional<FileSaveRequest> pending;
  std::set<std::string> used_operations;
};

// Editing state for one authenticated owner/workspace/file binding. The client
// owns the binding and calls this object on one thread. Bytes are never parsed,
// formatted, normalized or interpreted as authorization here.
class CodeBuffer final {
public:
  explicit CodeBuffer(FileVersion version);
  const std::string &Bytes() const;
  const FileVersion &Baseline() const;
  const std::optional<FileVersion> &RemoteVersion() const;
  const std::optional<FileSaveRequest> &PendingSave() const;
  FileSaveState SaveState() const;
  std::optional<FileSaveEffect> LastEffect() const;
  const std::string &SaveError() const;
  bool Dirty() const;

  void Edit(std::string bytes);
  void MarkDeleted();
  void Observe(FileVersion version);
  FileSaveRequest BeginSave(std::string operation_id,
                            std::optional<unsigned> permissions = {});
  // Known effects are terminal owner receipts. execution_finished must come
  // from the authenticated owner, never from a client observation timeout.
  bool CompleteSave(const std::string &operation_id, FileSaveEffect effect,
                    std::optional<FileVersion> readback, std::string error = {},
                    bool execution_finished = false);
  void Merge(FileVersion current, std::string merged_bytes, bool exists = true);
  void Discard();
  CodeBufferState Snapshot() const;
  // A restored in-flight observation is unknown until an owner receipt arrives.
  static CodeBuffer Resume(CodeBufferState state);

private:
  static void Validate(const FileVersion &version);
  FileVersion baseline_;
  std::string bytes_;
  bool exists_;
  std::optional<FileVersion> remote_;
  std::optional<FileSaveRequest> pending_;
  std::set<std::string> used_operations_;
  FileSaveState save_state_ = FileSaveState::Idle;
  std::optional<FileSaveEffect> last_effect_;
  std::string save_error_;
};
} // namespace naim::execution

#include "naim/execution/code_buffer.h"

#include <stdexcept>
#include <utility>

namespace naim::execution {
void CodeBuffer::Validate(const FileVersion &version) {
  if (version.revision.empty() ||
      (!version.exists && (!version.bytes.empty() || version.permissions)) ||
      (version.permissions && *version.permissions > 0777))
    throw std::invalid_argument("File version is incomplete");
}
CodeBuffer::CodeBuffer(FileVersion version)
    : baseline_(std::move(version)), bytes_(baseline_.bytes),
      exists_(baseline_.exists) {
  Validate(baseline_);
}
const std::string &CodeBuffer::Bytes() const { return bytes_; }
const FileVersion &CodeBuffer::Baseline() const { return baseline_; }
const std::optional<FileVersion> &CodeBuffer::RemoteVersion() const {
  return remote_;
}
const std::optional<FileSaveRequest> &CodeBuffer::PendingSave() const {
  return pending_;
}
FileSaveState CodeBuffer::SaveState() const { return save_state_; }
std::optional<FileSaveEffect> CodeBuffer::LastEffect() const {
  return last_effect_;
}
const std::string &CodeBuffer::SaveError() const { return save_error_; }
bool CodeBuffer::Dirty() const {
  return exists_ != baseline_.exists || (exists_ && bytes_ != baseline_.bytes);
}
void CodeBuffer::Edit(std::string bytes) {
  bytes_ = std::move(bytes);
  exists_ = true;
}
void CodeBuffer::MarkDeleted() { exists_ = false; }
void CodeBuffer::Observe(FileVersion version) {
  Validate(version);
  if (version.revision == baseline_.revision) {
    if (version != baseline_)
      throw std::runtime_error("The same file revision has different bytes");
    remote_.reset();
    return;
  }
  if (Dirty() || pending_) {
    remote_ = std::move(version);
    return;
  }
  baseline_ = std::move(version);
  bytes_ = baseline_.bytes;
  exists_ = baseline_.exists;
  remote_.reset();
}
FileSaveRequest CodeBuffer::BeginSave(std::string operation_id,
                                      std::optional<unsigned> permissions) {
  if ((permissions && *permissions > 0777) || (!exists_ && permissions))
    throw std::invalid_argument("Invalid file save permissions");
  if (operation_id.empty())
    throw std::invalid_argument("A file save requires an operation ID");
  if (used_operations_.contains(operation_id))
    throw std::invalid_argument("A save ID cannot identify another write");
  if (pending_)
    throw std::logic_error("Resolve the pending save before another write");
  if (remote_)
    throw std::logic_error("Resolve the changed file version before saving");
  if (!Dirty() && (!permissions || permissions == baseline_.permissions))
    throw std::logic_error("The file has no changes to save");
  FileSaveRequest prepared{std::move(operation_id), baseline_.revision,
                           exists_ ? bytes_ : std::string{}, exists_,
                           permissions};
  used_operations_.insert(prepared.operation_id);
  pending_ = std::move(prepared);
  save_state_ = FileSaveState::Saving;
  last_effect_.reset();
  save_error_.clear();
  return *pending_;
}
bool CodeBuffer::CompleteSave(const std::string &operation_id,
                              FileSaveEffect effect,
                              std::optional<FileVersion> readback,
                              std::string error, bool execution_finished) {
  if (!pending_ || pending_->operation_id != operation_id)
    return false;
  if (readback)
    Validate(*readback);
  save_error_ = std::move(error);
  last_effect_ = effect;
  if (effect == FileSaveEffect::Unknown) {
    if (execution_finished && readback) {
      // A terminal owner operation cannot write later. Its historical effect
      // remains unknown; the current file state can still be verified.
      if (readback->exists == pending_->exists &&
          readback->bytes == pending_->bytes &&
          (!pending_->permissions ||
           readback->permissions == pending_->permissions) &&
          (readback->revision != baseline_.revision ||
           *readback == baseline_)) {
        baseline_ = std::move(*readback);
        if (remote_ && *remote_ == baseline_)
          remote_.reset();
      } else if (*readback == baseline_) {
        remote_.reset();
      } else {
        remote_ = std::move(*readback);
      }
      pending_.reset();
      save_state_ = FileSaveState::Idle;
      return true;
    }
    save_state_ = FileSaveState::Unknown;
    if (readback)
      Observe(std::move(*readback));
    return true;
  }
  if (effect == FileSaveEffect::Applied) {
    if (!readback || readback->exists != pending_->exists ||
        readback->bytes != pending_->bytes ||
        (pending_->permissions &&
         readback->permissions != pending_->permissions) ||
        (readback->revision == baseline_.revision && *readback != baseline_)) {
      save_state_ = FileSaveState::Unknown;
      last_effect_ = FileSaveEffect::Unknown;
      save_error_ = "Save readback does not match the submitted bytes";
      if (readback)
        remote_ = std::move(*readback);
      return true;
    }
    baseline_ = std::move(*readback);
    if (remote_ && *remote_ == baseline_)
      remote_.reset();
  }
  pending_.reset();
  save_state_ = FileSaveState::Idle;
  if (effect == FileSaveEffect::NotApplied && readback)
    Observe(std::move(*readback));
  return true;
}
void CodeBuffer::Merge(FileVersion current, std::string merged_bytes,
                       bool exists) {
  Validate(current);
  if (pending_)
    throw std::logic_error("Resolve the pending save before a merge");
  baseline_ = std::move(current);
  bytes_ = std::move(merged_bytes);
  exists_ = exists;
  remote_.reset();
  save_error_.clear();
}
void CodeBuffer::Discard() {
  if (pending_)
    throw std::logic_error(
        "Resolve the pending save before discarding its record");
  if (remote_)
    baseline_ = std::move(*remote_);
  remote_.reset();
  bytes_ = baseline_.bytes;
  exists_ = baseline_.exists;
  save_error_.clear();
}
CodeBufferState CodeBuffer::Snapshot() const {
  return {baseline_, bytes_, exists_, remote_, pending_, used_operations_};
}
CodeBuffer CodeBuffer::Resume(CodeBufferState state) {
  CodeBuffer result(std::move(state.baseline));
  if (state.remote)
    Validate(*state.remote);
  if (state.pending &&
      (state.pending->operation_id.empty() ||
       state.pending->expected_revision != result.baseline_.revision ||
       (!state.pending->exists &&
        (!state.pending->bytes.empty() || state.pending->permissions)) ||
       (state.pending->permissions && *state.pending->permissions > 0777)))
    throw std::invalid_argument("The saved file operation is incomplete");
  result.bytes_ = std::move(state.bytes);
  result.exists_ = state.exists;
  result.remote_ = std::move(state.remote);
  result.used_operations_ = std::move(state.used_operations);
  result.pending_ = std::move(state.pending);
  if (result.pending_) {
    result.used_operations_.insert(result.pending_->operation_id);
    result.save_state_ = FileSaveState::Unknown;
    result.last_effect_ = FileSaveEffect::Unknown;
    result.save_error_ =
        "Check the saved operation with its owner before another write";
  }
  return result;
}
} // namespace naim::execution

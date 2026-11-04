#include "naim/execution/code_buffer.h"

#include <iostream>
#include <stdexcept>

using namespace naim::execution;
namespace {
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void rejects(F run, const char *message) {
  bool failed = false;
  try {
    run();
  } catch (const std::exception &) {
    failed = true;
  }
  expect(failed, message);
}
} // namespace
int main() {
  CodeBuffer buffer({"v1", "first\r\n"});
  buffer.Edit("mine\r\n");
  buffer.Observe({"v2", "external\r\n"});
  expect(buffer.Bytes() == "mine\r\n" && buffer.Baseline().revision == "v1" &&
             buffer.RemoteVersion()->revision == "v2",
         "external file observation overwrote unsaved user input");
  rejects([&] { buffer.BeginSave("write-1"); },
          "conflicting file was overwritten");
  buffer.Merge({"v2", "external\r\n"}, "merged\r\n");
  const auto save = buffer.BeginSave("write-1");
  expect(save.expected_revision == "v2" && save.bytes == "merged\r\n",
         "save lost its expected version or exact bytes");
  buffer.Edit("typed while saving\r\n");
  buffer.CompleteSave("write-1", FileSaveEffect::Applied,
                      FileVersion{"v3", "merged\r\n"});
  expect(buffer.Dirty() && buffer.Bytes() == "typed while saving\r\n" &&
             buffer.Baseline().revision == "v3",
         "save acknowledgement discarded input typed during the save");
  buffer.BeginSave("write-2");
  expect(!buffer.CompleteSave("write-1", FileSaveEffect::Applied,
                              FileVersion{"v3", "merged\r\n"}),
         "duplicate old receipt completed another save");
  buffer.CompleteSave("write-2", FileSaveEffect::Unknown, std::nullopt,
                      "connection lost");
  expect(buffer.SaveState() == FileSaveState::Unknown && buffer.PendingSave(),
         "unknown write outcome was lost");
  rejects([&] { buffer.BeginSave("retry"); },
          "unknown write was blindly retried");
  rejects([&] { buffer.Discard(); }, "unknown effect record was discarded");
  buffer.CompleteSave("write-2", FileSaveEffect::Applied,
                      FileVersion{"v4", "typed while saving\r\n"});
  expect(!buffer.Dirty() && !buffer.PendingSave(),
         "verified readback did not settle the save");
  buffer.Observe({"v5", "fresh\n"});
  expect(buffer.Bytes() == "fresh\n" && !buffer.Dirty(),
         "clean buffer did not follow a new file version");
  buffer.Edit(std::string("a\0b", 3));
  rejects([&] { buffer.BeginSave("write-1"); },
          "new edit reused an old save identity and could accept its stale "
          "receipt");
  buffer.BeginSave("binary");
  buffer.CompleteSave("binary", FileSaveEffect::Applied,
                      FileVersion{"v6", "wrong"});
  expect(buffer.SaveState() == FileSaveState::Unknown && buffer.Dirty(),
         "different readback bytes were accepted as the saved content");
  buffer.CompleteSave("binary", FileSaveEffect::NotApplied,
                      FileVersion{"v5", "fresh\n"});
  buffer.Merge({"v5", "fresh\n"}, std::string("a\0b", 3));
  expect(buffer.BeginSave("binary-fixed").bytes == std::string("a\0b", 3),
         "binary buffer content was normalized");
  buffer.CompleteSave("binary-fixed", FileSaveEffect::Applied,
                      FileVersion{"v6", std::string("a\0b", 3)});
  buffer.MarkDeleted();
  const auto removal = buffer.BeginSave("delete");
  expect(!removal.exists && removal.bytes.empty(),
         "file removal has invalid payload");
  buffer.CompleteSave("delete", FileSaveEffect::Applied,
                      FileVersion{"absent-1", "", false});
  expect(!buffer.Dirty() && !buffer.Baseline().exists,
         "file removal did not settle");
  buffer.Edit("");
  expect(buffer.Dirty(),
         "creating an empty file was confused with an absent file");
  rejects([&] { buffer.Observe({"absent-1", "impossible", false}); },
          "invalid absent-file version was accepted");
  {
    CodeBuffer recovered({"old", "before"});
    recovered.Edit("after");
    recovered.BeginSave("interrupted");
    recovered.CompleteSave("interrupted", FileSaveEffect::Unknown,
                           FileVersion{"new", "after"}, "reply lost");
    expect(recovered.PendingSave().has_value(),
           "matching bytes alone resolved a potentially running operation");
    recovered.CompleteSave("interrupted", FileSaveEffect::Unknown,
                           FileVersion{"new", "after"}, "receipt unavailable",
                           true);
    expect(!recovered.Dirty() && !recovered.PendingSave() &&
               recovered.LastEffect() == FileSaveEffect::Unknown,
           "terminal reconciliation invented an effect or kept a settled file "
           "blocked");
  }
  {
    CodeBuffer original({"baseline", "before"});
    original.Edit("pending bytes");
    original.BeginSave("saved-pending-id");
    original.Edit("later typing");
    original.Observe({"external", "external edit"});
    auto resumed = CodeBuffer::Resume(original.Snapshot());
    expect(resumed.SaveState() == FileSaveState::Unknown &&
               resumed.Bytes() == "later typing" && resumed.Dirty() &&
               resumed.PendingSave()->bytes == "pending bytes" &&
               resumed.RemoteVersion()->bytes == "external edit",
           "buffer restart lost the pending snapshot or later edits");
    rejects([&] { resumed.BeginSave("another-id"); },
            "restored uncertainty permitted a new write");
    resumed.CompleteSave("saved-pending-id", FileSaveEffect::NotApplied,
                         FileVersion{"external", "external edit"});
    rejects([&] { resumed.BeginSave("saved-pending-id"); },
            "restart lost an operation ID binding");
    auto invalid = original.Snapshot();
    invalid.pending->expected_revision = "wrong base";
    rejects([&] { CodeBuffer::Resume(invalid); },
            "invalid saved pending operation was restored");
  }
  {
    CodeBuffer reverted({"original-version", "original"});
    reverted.Edit("local edits");
    reverted.Observe({"external-version", "external edits"});
    reverted.Observe({"original-version", "original"});
    expect(
        !reverted.RemoteVersion() && reverted.Dirty() &&
            reverted.Bytes() == "local edits",
        "an owner revert retained a stale conflict or discarded local edits");
    expect(reverted.BeginSave("after-owner-revert").expected_revision ==
               "original-version",
           "a verified owner revert blocked the next save");
  }
  {
    CodeBuffer unchanged({"base", "before"});
    unchanged.Edit("local edits");
    unchanged.BeginSave("old-operation");
    unchanged.CompleteSave("old-operation", FileSaveEffect::Unknown,
                           FileVersion{"base", "before"}, "owner result lost",
                           true);
    expect(unchanged.Dirty() && !unchanged.PendingSave() &&
               !unchanged.RemoteVersion() &&
               unchanged.LastEffect() == FileSaveEffect::Unknown,
           "terminal readback of an unchanged file invented a conflict or "
           "success");
    expect(unchanged.BeginSave("new-operation").bytes == "local edits",
           "terminal unchanged readback blocked a new explicit save");
  }
  {
    CodeBuffer mode_only({"base-mode", "same bytes", true, 0600});
    const auto request = mode_only.BeginSave("restore-mode-only", 0640);
    expect(request.permissions == 0640 && request.bytes == "same bytes",
           "A mode-only restore lost its exact save intent");
    auto resumed = CodeBuffer::Resume(mode_only.Snapshot());
    expect(resumed.PendingSave()->permissions == 0640,
           "A restarted mode-only save lost its permissions");
    resumed.CompleteSave("restore-mode-only", FileSaveEffect::Applied,
                         FileVersion{"saved-mode", "same bytes", true, 0640});
    expect(!resumed.Dirty() && !resumed.PendingSave() &&
               resumed.Baseline().permissions == 0640,
           "A mode-only receipt did not settle the save");
    rejects([&] { resumed.BeginSave("unchanged-mode-save", 0640); },
            "An unchanged explicit mode created a duplicate write");
    resumed.MarkDeleted();
    rejects([&] { resumed.BeginSave("invalid-absent-mode", 0640); },
            "An absent file accepted permissions");
  }
  std::cout << "code buffers: conflicts, in-flight edits, readback and unknown "
               "effects PASS\n";
}

#include "naim/execution/workspace_file_protocol.h"
#include "naim/execution/workspace_files.h"

#include <atomic>
#include <iostream>
#include <random>
#include <sqlite3.h>
#include <stdexcept>
#include <thread>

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
FileSaveRequest save(const FileVersion &before, std::string id,
                     std::string bytes, bool exists = true) {
  return {std::move(id), before.revision, std::move(bytes), exists};
}
} // namespace
int main() {
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("maglev-workspace-files-" + std::to_string(std::random_device{}()));
  expect(std::filesystem::create_directory(directory), "temporary collision");
  const auto root = directory / "project", state = directory / "private";
  std::filesystem::create_directory(root);
  try {
    WorkspaceFiles owner(root, state, "principal-one", {});
    const auto missing = owner.Read("source.cpp");
    expect(!missing.exists && missing.bytes.empty(), "missing file differs");
    expect(owner.Read("other.cpp").revision != missing.revision,
           "file revision was not bound to its resource path");
    {
      WorkspaceFiles other_identity(root, state, "other-principal", {});
      expect(other_identity.Read("source.cpp").revision != missing.revision,
             "file revision was not bound to its principal");
      const auto other_root = directory / "another-project";
      std::filesystem::create_directory(other_root);
      WorkspaceFiles other_project(other_root, state, "principal-one", {});
      expect(other_project.Read("source.cpp").revision != missing.revision,
             "file revision was not bound to its project");
      rejects(
          [&] {
            other_project.Abandon(
                "source.cpp", save(missing, "operation-wrong-root", "content"));
          },
          "another project closed an unresolved save ID");
    }
    const std::string bytes = "const auto s = object. member;\r\n// Привет\n";
    auto request = save(missing, "operation-create-001", bytes);
    const auto applied = owner.Save("source.cpp", request);
    expect(applied.effect == FileSaveEffect::Applied &&
               applied.readback->bytes == bytes && applied.execution_finished,
           "exact save or terminal receipt differs");
    CodeBuffer buffer(missing);
    buffer.Edit(bytes);
    const auto pending = buffer.BeginSave(request.operation_id);
    buffer.Edit(bytes + "// later typing\n");
    expect(buffer.CompleteSave(pending.operation_id, applied.effect,
                               applied.readback, applied.error,
                               applied.execution_finished) &&
               buffer.Dirty() && buffer.Bytes().ends_with("// later typing\n"),
           "owner receipt discarded text typed during a save");
    expect(owner.Checkpoint(request.operation_id) == missing,
           "create checkpoint is not absence");
    {
      const auto unseen = save(owner.Read("not-sent.cpp"),
                               "operation-never-sent", "late content");
      const auto stopped = owner.Abandon("not-sent.cpp", unseen);
      expect(stopped.effect == FileSaveEffect::NotApplied &&
                 stopped.execution_finished,
             "unseen save was not closed");
      expect(owner.Save("not-sent.cpp", unseen).effect ==
                     FileSaveEffect::NotApplied &&
                 !owner.Read("not-sent.cpp").exists,
             "delayed stopped save wrote a file");
      rejects([&] { owner.Checkpoint(unseen.operation_id); },
              "stopped unseen save invented a checkpoint");
      expect(owner.Abandon("source.cpp", request).effect ==
                 FileSaveEffect::Applied,
             "stopping an applied save invented a rollback");
    }
    {
      const auto raw = workspace_file_operation(owner, "file_read",
                                                {{"path", "source.cpp"}});
      expect(raw.at("file").at("revision") == applied.readback->revision,
             "file protocol changed the owner version");
      const auto opened = workspace_file_operation(owner, "file_download_begin",
                                                   {{"path", "source.cpp"}})
                              .at("file");
      expect(opened.at("revision") == raw.at("file").at("revision") &&
                 !opened.contains("contentBase64"),
             "Opening a file changed its version or returned full content");
      const auto part =
          workspace_file_operation(owner, "file_download_part",
                                   {{"transferId", opened.at("transferId")},
                                    {"offset", 0},
                                    {"count", opened.at("size")}});
      expect(part.at("contentBase64") == raw.at("file").at("contentBase64"),
             "Opening a small file lost exact paged bytes");
      workspace_file_operation(owner, "file_download_release",
                               {{"transferId", opened.at("transferId")}});
      auto bad = Json{{"path", "bad.cpp"},
                      {"operationId", "operation-invalid-64"},
                      {"expectedRevision", owner.Read("bad.cpp").revision},
                      {"contentBase64", "===="},
                      {"exists", true}};
      rejects([&] { workspace_file_operation(owner, "file_save", bad); },
              "invalid Base64 padding reached the file owner");
      bad["contentBase64"] = "YQ==";
      expect(workspace_file_operation(owner, "file_save", bad).at("effect") ==
                     "applied" &&
                 owner.Read("bad.cpp").bytes == "a",
             "file protocol changed decoded bytes");
      auto binary = bad;
      binary["path"] = "binary.bin";
      binary["operationId"] = "operation-binary-01";
      binary["expectedRevision"] = owner.Read("binary.bin").revision;
      binary["contentBase64"] = "YQBi";
      expect(
          workspace_file_operation(owner, "file_save", binary).at("effect") ==
                  "applied" &&
              owner.Read("binary.bin").bytes == std::string("a\0b", 3) &&
              workspace_file_operation(owner, "file_read",
                                       {{"path", "binary.bin"}})
                      .at("file")
                      .at("contentBase64") == "YQBi",
          "binary bytes changed across the file protocol");
    }
    TaskFile::write(root, "source.cpp", "external version", {});
    {
      const auto initial = owner.Read("permissions.sh");
      FileSaveRequest create{"permission-create-0001", initial.revision,
                             "#!/bin/sh\necho hello\n", true, 0600};
      const auto created = owner.Save("permissions.sh", create);
      expect(created.effect == FileSaveEffect::Applied &&
                 created.readback->permissions == 0600,
             "Explicit creation permissions were not verified");
      std::filesystem::permissions(root / "permissions.sh",
                                   std::filesystem::perms(0700));
      const auto outside = owner.Read("permissions.sh");
      expect(outside.revision != created.readback->revision &&
                 outside.bytes == created.readback->bytes,
             "A permissions-only change did not change the file version");
      expect(owner.Save("permissions.sh",
                        {"permission-conflict-0001", created.readback->revision,
                         "overwritten", true})
                     .effect == FileSaveEffect::NotApplied,
             "A stale write ignored outside permission changes");
      FileSaveRequest change{"permission-change-0001", outside.revision,
                             outside.bytes, true, 0640};
      const auto changed = owner.Save("permissions.sh", change);
      expect(changed.effect == FileSaveEffect::Applied &&
                 owner.Checkpoint(change.operation_id).permissions == 0700,
             "A permission change lost the previous mode checkpoint");
      std::filesystem::permissions(root / "permissions.sh",
                                   std::filesystem::perms(0600));
      WorkspaceFiles restarted(root, state, "principal-one", {});
      expect(restarted.Receipt(change.operation_id).readback->permissions ==
                 0640,
             "A historical receipt used the current file permissions");
      auto different = change;
      different.permissions = 0750;
      rejects([&] { restarted.Save("permissions.sh", different); },
              "A repeated save ID accepted different permissions");
      const auto checkpoint = restarted.Checkpoint(change.operation_id);
      const auto current = restarted.Read("permissions.sh");
      expect(restarted.Save("permissions.sh",
                            {"permission-restore-0001", current.revision,
                             checkpoint.bytes, checkpoint.exists,
                             checkpoint.permissions})
                         .effect == FileSaveEffect::Applied &&
                 restarted.Read("permissions.sh").permissions == 0700,
             "Checkpoint restore did not retain the previous executable bit");
      different.operation_id = "permission-special-0001";
      different.permissions = 04755;
      rejects([&] { restarted.Save("permissions.sh", different); },
              "A write accepted privileged permission bits");
    }
    expect(owner.Save("source.cpp", request).readback->bytes == bytes,
           "idempotent receipt is not the recorded commit version");
    expect(owner.Read("source.cpp").bytes == "external version",
           "duplicate save overwrote an external edit");
    auto conflict = save(*applied.readback, "operation-conflict-1", "bad");
    const auto rejected = owner.Save("source.cpp", conflict);
    expect(rejected.effect == FileSaveEffect::NotApplied &&
               rejected.readback->bytes == "external version",
           "stale save did not retain the external edit");
    conflict.bytes = "different bytes";
    rejects([&] { owner.Save("source.cpp", conflict); },
            "conflict receipt allowed reuse with a different request");
    {
      WorkspaceFiles reopened(root, state, "principal-one", {});
      expect(reopened.Receipt(request.operation_id).readback->bytes == bytes,
             "receipt was lost after owner restart");
      WorkspaceFiles other(root, state, "principal-two", {});
      rejects([&] { other.Receipt(request.operation_id); },
              "another principal read the private receipt");
      rejects([&] { other.Checkpoint(request.operation_id); },
              "another principal read the private checkpoint");
    }
    const auto before_race = owner.Read("race.txt");
    std::atomic<int> succeeded = 0, conflicts = 0, failures = 0;
    auto race = [&](std::string id) {
      try {
        WorkspaceFiles concurrent(root, state, "principal-one", {});
        const auto result =
            concurrent.Save("race.txt", save(before_race, id, id));
        if (result.effect == FileSaveEffect::Applied)
          ++succeeded;
        else if (result.effect == FileSaveEffect::NotApplied)
          ++conflicts;
        else
          ++failures;
      } catch (...) {
        ++failures;
      }
    };
    std::thread first(race, "operation-race-first");
    std::thread second(race, "operation-race-second");
    first.join();
    second.join();
    expect(succeeded == 1 && conflicts == 1 && failures == 0,
           "concurrent owners bypassed the shared workspace lock");
    const auto before_delete = owner.Read("source.cpp");
    const auto deleted = owner.Save(
        "source.cpp", save(before_delete, "operation-delete-001", "", false));
    expect(deleted.effect == FileSaveEffect::Applied &&
               !deleted.readback->exists &&
               owner.Checkpoint("operation-delete-001") == before_delete,
           "delete lost its original checkpoint");
    const auto checkpoint = owner.Checkpoint("operation-delete-001");
    const auto restored =
        owner.Save("source.cpp", save(*deleted.readback, "operation-restore-01",
                                      checkpoint.bytes, checkpoint.exists));
    expect(restored.effect == FileSaveEffect::Applied &&
               owner.Read("source.cpp") == checkpoint,
           "explicit checkpoint restore changed original bytes");
    {
      // Simulate a stopped owner after the filesystem effect but before its
      // terminal journal update. Production has no test hook or auto replay.
      sqlite3 *database = nullptr;
      expect(sqlite3_open((state / "files.sqlite").c_str(), &database) ==
                 SQLITE_OK,
             "cannot open crash fixture journal");
      const auto result =
          sqlite3_exec(database,
                       "UPDATE saves SET effect=2,finished=0 WHERE "
                       "operation_id='operation-create-001'",
                       nullptr, nullptr, nullptr);
      sqlite3_close(database);
      expect(result == SQLITE_OK, "cannot prepare crash fixture");
      WorkspaceFiles recovered(root, state, "principal-one", {});
      const auto uncertain = recovered.Receipt(request.operation_id);
      expect(uncertain.effect == FileSaveEffect::Unknown &&
                 uncertain.execution_finished &&
                 uncertain.readback == owner.Read("source.cpp"),
             "owner recovery invented a successful or running effect");
      const auto before_replay = owner.Read("source.cpp");
      expect(recovered.Save("source.cpp", request).effect ==
                     FileSaveEffect::Unknown &&
                 owner.Read("source.cpp") == before_replay,
             "uncertain write was replayed");
    }
    rejects([&] { owner.Read("../private/files.sqlite"); },
            "path escaped workspace");
    rejects([&] { WorkspaceFiles unsafe(root, root / "private", "user", {}); },
            "journal inside task folder was allowed");
    {
      WorkspaceFiles limited(root, directory / "limited", "user", {}, {4, 5});
      const auto absent = limited.Read("small.txt");
      rejects(
          [&] {
            limited.Save("small.txt",
                         save(absent, "operation-oversized", "12345"));
          },
          "oversized save was silently truncated");
      expect(
          limited.Save("small.txt", save(absent, "operation-small-001", "1234"))
                  .effect == FileSaveEffect::Applied,
          "bounded save failed");
      rejects(
          [&] {
            limited.Save("small.txt", save(limited.Read("small.txt"),
                                           "operation-store-full", "12"));
          },
          "checkpoint capacity was ignored");
      expect(limited.Read("small.txt").bytes == "1234",
             "full checkpoint store allowed a file effect");
    }
    std::filesystem::remove_all(directory);
    std::cout
        << "workspace files: exact bytes, versions, receipts, checkpoints, "
           "restart, concurrency and storage bounds PASS\n";
  } catch (...) {
    std::filesystem::remove_all(directory);
    throw;
  }
}

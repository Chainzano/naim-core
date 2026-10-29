#include "naim/execution/workspace_file_client.h"
#include <future>
#include <iostream>
#include <latch>
#include <random>
#include <stdexcept>

using namespace naim::execution;
namespace {
int checks = 0;
void expect(bool value, const char *message) {
  ++checks;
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
Json save(const FileVersion &before, const std::string &path,
          const std::string &id, const std::string &bytes) {
  return {{"path", path},
          {"operationId", id},
          {"expectedRevision", before.revision},
          {"contentBase64", encode_binary_base64(bytes)},
          {"exists", true}};
}
FileUploadRequest intent(const FileVersion &before, const std::string &id,
                         const std::string &bytes) {
  return {id, before.revision, workspace_file_content_sha256(bytes),
          bytes.size(), true};
}
std::string decoded(const Json &reply) {
  return decode_binary_base64(
      reply.at("file").at("contentBase64").get<std::string>(),
      64ULL * 1024 * 1024);
}
void fill(WorkspaceFiles &owner, const FileUploadRequest &upload,
          const std::string &bytes) {
  for (std::size_t offset = 0; offset < bytes.size();
       offset += workspace_control_file_bytes)
    owner.Upload(
        upload.operation_id, offset,
        std::string_view(bytes).substr(offset, workspace_control_file_bytes));
}
} // namespace
int main() {
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("maglev-file-transfer-" + std::to_string(std::random_device{}()));
  expect(std::filesystem::create_directory(directory),
         "Temporary directory collision");
  const auto root = directory / "project", state = directory / "private";
  std::filesystem::create_directory(root);
  std::string payload(900000, '\0');
  for (std::size_t i = 0; i < payload.size(); ++i)
    payload[i] = static_cast<char>((i * 131U) & 255U);
  try {
    {
      WorkspaceFiles owner(root, state, "one", {});
      const WorkspaceFileExchange exchange = [&](const std::string &op,
                                                 const Json &body) {
        expect(body.dump().size() < 1024 * 1024,
               "A file request exceeded the native control frame");
        return workspace_file_operation(owner, op, body);
      };
      const auto request = save(owner.Read("large.bin"), "large.bin",
                                "large-operation-0001", payload);
      expect(request.dump().size() > 1024 * 1024,
             "Fixture did not exceed a native frame");
      const auto reply = request_workspace_file(exchange, "file_save", request);
      expect(reply.at("effect") == "applied" && decoded(reply) == payload &&
                 owner.Read("large.bin").bytes == payload,
             "Large binary save changed bytes or failed across the native "
             "client route");
      auto executable = save(owner.Read("large-script.sh"), "large-script.sh",
                             "large-permissions-0001", payload);
      executable["permissions"] = 0750;
      const auto executable_reply =
          request_workspace_file(exchange, "file_save", executable);
      expect(executable_reply.at("effect") == "applied" &&
                 executable_reply.at("file").at("permissions") == 0750 &&
                 owner.Read("large-script.sh").permissions == 0750,
             "A chunked save dropped explicit permissions");
      const auto observed_mode = request_workspace_file(
          exchange, "file_read", {{"path", "large-script.sh"}});
      expect(observed_mode.at("file").at("permissions") == 0750,
             "A chunked snapshot lost its observed permissions");
      const auto false_mode = request_workspace_file(
          [&](const std::string &op, const Json &body) {
            auto result = exchange(op, body);
            if (op == "file_download_part")
              result["transfer"]["permissions"] = 0600;
            return result;
          },
          "file_read", {{"path", "large-script.sh"}});
      expect(false_mode.at("status") == "error" && !false_mode.contains("file"),
             "The client accepted another snapshot's permission metadata");
      owner.ReleaseDownload(false_mode.at("fileTransfer").at("transferId"));
      std::filesystem::permissions(root / "large-script.sh",
                                   std::filesystem::perms(0600));
      const auto repeated_mode =
          request_workspace_file(exchange, "file_save", executable);
      expect(
          repeated_mode.at("file").at("permissions") == 0750 &&
              owner.Read("large-script.sh").permissions == 0600,
          "A repeated upload changed current permissions or lost its receipt");
      auto different_mode = executable;
      different_mode["permissions"] = 0700;
      rejects(
          [&] {
            request_workspace_file(exchange, "file_save", different_mode);
          },
          "A repeated upload accepted another permission intent");
      auto abandoned_mode =
          save(owner.Read("never-executable.sh"), "never-executable.sh",
               "large-mode-abandon-0001", payload);
      abandoned_mode["permissions"] = 0700;
      expect(request_workspace_file(exchange, "file_abandon", abandoned_mode)
                         .at("effect") == "not_applied" &&
                 request_workspace_file(exchange, "file_save", abandoned_mode)
                         .at("effect") == "not_applied" &&
                 !owner.Read("never-executable.sh").exists,
             "A delayed permission upload bypassed its cancellation receipt");
      TaskFile::write(root, "large.bin", "external change", {});
      const auto repeated =
          request_workspace_file(exchange, "file_save", request);
      expect(decoded(repeated) == payload &&
                 owner.Read("large.bin").bytes == "external change",
             "Repeated large save overwrote an external edit or lost the "
             "historical commit");
      expect(owner.AbortUpload("large-operation-0001").effect ==
                 FileSaveEffect::Applied,
             "Stopping an applied upload invented rollback");
      TaskFile::write(root, "large.bin", payload, {});
      bool changed = false;
      const auto snapshot = request_workspace_file(
          [&](const std::string &op, const Json &body) {
            auto result = exchange(op, body);
            if (op == "file_download_part" && !changed) {
              changed = true;
              TaskFile::write(root, "large.bin", "changed during download", {});
            }
            return result;
          },
          "file_read", {{"path", "large.bin"}});
      expect(decoded(snapshot) == payload &&
                 owner.Read("large.bin").bytes == "changed during download",
             "Download mixed file versions");
      TaskFile::write(root, "large.bin", payload, {});
      const auto bad = request_workspace_file(
          [&](const std::string &op, const Json &body) {
            auto result = exchange(op, body);
            if (op == "file_download_part") {
              auto bytes = decode_binary_base64(
                  result.at("contentBase64").get<std::string>());
              bytes.at(0) ^= 1;
              result["contentBase64"] = encode_binary_base64(bytes);
            }
            return result;
          },
          "file_read", {{"path", "large.bin"}});
      expect(bad.at("status") == "error" && bad.contains("fileTransfer") &&
                 !bad.contains("file"),
             "Corrupt data was accepted or lost its continuation handle");
      owner.ReleaseDownload(
          bad.at("fileTransfer").at("transferId").get<std::string>());
      const auto wrong_source = request_workspace_file(
          [&](const std::string &op, const Json &body) {
            auto result = exchange(op, body);
            if (op == "file_download_part")
              result["transfer"]["revision"] = "another-source";
            return result;
          },
          "file_receipt", {{"operationId", "large-operation-0001"}});
      expect(
          wrong_source.at("effect") == "applied" &&
              !wrong_source.contains("file") &&
              wrong_source.contains("readbackError"),
          "Wrong-source readback erased a known effect or passed validation");
      owner.ReleaseDownload(
          wrong_source.at("fileTransfer").at("transferId").get<std::string>());
      const auto lost = save(owner.Read("lost.bin"), "lost.bin",
                             "lost-commit-operation", payload);
      rejects(
          [&] {
            request_workspace_file(
                [&](const std::string &op, const Json &body) {
                  auto result = exchange(op, body);
                  if (op == "file_upload_commit")
                    throw std::runtime_error("Injected lost commit reply");
                  return result;
                },
                "file_save", lost);
          },
          "A lost commit acknowledgement was reported as observed completion");
      expect(owner.Read("lost.bin").bytes == payload,
             "Lost reply lost the real committed bytes");
      TaskFile::write(root, "lost.bin", "later version", {});
      expect(decoded(request_workspace_file(exchange, "file_save", lost)) ==
                     payload &&
                 owner.Read("lost.bin").bytes == "later version",
             "Recovery repeated an effect after a lost commit reply");
    }
    FileUploadRequest interrupted;
    Json original;
    {
      WorkspaceFiles owner(root, state, "one", {});
      const auto before = owner.Read("resume.bin");
      interrupted = intent(before, "resumable-upload-0001", payload);
      original = save(before, "resume.bin", interrupted.operation_id, payload);
      bool lost = false;
      rejects(
          [&] {
            request_workspace_file(
                [&](const std::string &op, const Json &body) {
                  auto result = workspace_file_operation(owner, op, body);
                  if (op == "file_upload_part" && !lost) {
                    lost = true;
                    throw std::runtime_error("Lost chunk reply");
                  }
                  return result;
                },
                "file_save", original);
          },
          "Lost chunk acknowledgement was ignored");
      expect(owner.BeginUpload("resume.bin", interrupted).received ==
                     workspace_control_file_bytes &&
                 !owner.Read("resume.bin").exists,
             "A partial upload lost its cursor or changed a project file");
      const auto receipt = owner.Receipt(interrupted.operation_id);
      expect(receipt.effect == FileSaveEffect::Unknown &&
                 !receipt.execution_finished,
             "A staged upload was called a terminal absent effect");
      rejects([&] { owner.CommitUpload(interrupted.operation_id); },
              "Incomplete upload reached a file save");
      expect(owner.Upload(interrupted.operation_id, 0,
                          std::string_view(payload).substr(
                              0, workspace_control_file_bytes))
                     .received == workspace_control_file_bytes,
             "A repeated chunk changed the saved cursor");
      rejects([&] { owner.Upload(interrupted.operation_id, 0, "changed"); },
              "Changed repeated chunk was accepted");
      rejects(
          [&] {
            workspace_file_operation(owner, "file_upload_part",
                                     {{"operationId", interrupted.operation_id},
                                      {"offset", -1},
                                      {"contentBase64", "YQ=="}});
          },
          "A negative wire cursor reached upload storage");
      rejects(
          [&] {
            owner.Abandon("other.bin",
                          {interrupted.operation_id,
                           owner.Read("other.bin").revision, payload, true});
          },
          "Stopping another resource closed the retained upload");
      WorkspaceFiles other(root, state, "two", {});
      rejects([&] { other.CommitUpload(interrupted.operation_id); },
              "Another principal accessed an upload");
      rejects([&] { other.BeginUpload("resume.bin", interrupted); },
              "A foreign revision authorized an upload");
    }
    {
      WorkspaceFiles owner(root, state, "one", {});
      std::optional<std::uint64_t> first_offset;
      const auto reply = request_workspace_file(
          [&](const std::string &op, const Json &body) {
            if (op == "file_upload_part" && !first_offset)
              first_offset = body.at("offset").get<std::uint64_t>();
            return workspace_file_operation(owner, op, body);
          },
          "file_save", original);
      expect(first_offset == workspace_control_file_bytes &&
                 decoded(reply) == payload &&
                 owner.Read("resume.bin").bytes == payload,
             "Restart failed to resume the retained upload cursor");
      const auto before = owner.Read("stopped.bin");
      const auto stopped = intent(before, "never-started-upload", payload);
      const auto closed = owner.AbortUpload("stopped.bin", stopped);
      expect(closed.effect == FileSaveEffect::NotApplied &&
                 closed.execution_finished,
             "Stopping an unseen upload did not close the operation ID");
      owner.BeginUpload("stopped.bin", stopped);
      expect(owner.CommitUpload(stopped.operation_id).effect ==
                     FileSaveEffect::NotApplied &&
                 owner.Save("stopped.bin", {stopped.operation_id,
                                            before.revision, payload, true})
                         .effect == FileSaveEffect::NotApplied &&
                 !owner.Read("stopped.bin").exists,
             "A delayed staged or direct save bypassed cancellation");
      auto changed = stopped;
      changed.sha256 = workspace_file_content_sha256("different");
      rejects([&] { owner.BeginUpload("stopped.bin", changed); },
              "Closed upload ID accepted another intent");
      auto corrupt =
          intent(owner.Read("hash.bin"), "wrong-hash-upload-001", payload);
      corrupt.sha256.assign(64, '0');
      owner.BeginUpload("hash.bin", corrupt);
      fill(owner, corrupt, payload);
      rejects([&] { owner.CommitUpload(corrupt.operation_id); },
              "Bad full-file hash reached a file save");
      expect(!owner.Read("hash.bin").exists,
             "Checksum failure changed a project file");
      owner.AbortUpload("hash.bin", corrupt);
      const auto read = owner.BeginDownload(
          "snapshot-operation-001", FileTransferSource::Current, "resume.bin");
      TaskFile::write(root, "resume.bin", "new version", {});
      expect(owner.BeginDownload(read.id, FileTransferSource::Current,
                                 "resume.bin")
                         .revision == read.revision &&
                 owner.Download(read.id, 0, 128).bytes ==
                     payload.substr(0, 128),
             "Repeated snapshot admission selected a new source");
      rejects(
          [&] {
            owner.BeginDownload(read.id, FileTransferSource::Current,
                                "large.bin");
          },
          "Snapshot ID accepted another source");
      owner.ReleaseDownload(read.id);
      rejects([&] { owner.Download(read.id, 0, 128); },
              "Released snapshot returned data");
      const auto race =
          intent(owner.Read("race.bin"), "racing-upload-00001", payload);
      owner.BeginUpload("race.bin", race);
      fill(owner, race, payload);
      WorkspaceFiles peer(root, state, "one", {});
      std::latch start(1);
      auto commit = std::async(std::launch::async, [&] {
        start.wait();
        return owner.CommitUpload(race.operation_id);
      });
      auto abort = std::async(std::launch::async, [&] {
        start.wait();
        return peer.AbortUpload("race.bin", race);
      });
      start.count_down();
      const auto committed = commit.get(), cancelled = abort.get();
      expect(committed.effect == cancelled.effect &&
                 ((committed.effect == FileSaveEffect::Applied &&
                   owner.Read("race.bin").bytes == payload) ||
                  (committed.effect == FileSaveEffect::NotApplied &&
                   !owner.Read("race.bin").exists)),
             "Concurrent commit and stop produced inconsistent effects");
    }
    {
      WorkspaceFileLimits limits;
      limits.transfer_bytes = 1024;
      limits.transfer_records = 2;
      WorkspaceFiles owner(root, directory / "limited", "one", {}, limits);
      const std::string bytes(1024, 'x');
      auto first = intent(owner.Read("quota.bin"), "quota-upload-00001", bytes);
      auto second =
          intent(owner.Read("quota2.bin"), "quota-upload-00002", bytes);
      owner.BeginUpload("quota.bin", first);
      rejects([&] { owner.BeginUpload("quota2.bin", second); },
              "Transfer byte quota was ignored");
      owner.AbortUpload("quota.bin", first);
      owner.BeginUpload("quota2.bin", second);
      owner.AbortUpload("quota2.bin", second);
      const auto third =
          intent(owner.Read("quota3.bin"), "quota-upload-00003", bytes);
      owner.BeginUpload("quota3.bin", third);
      owner.AbortUpload("quota3.bin", third);
      expect(owner.CommitUpload(first.operation_id).effect ==
                 FileSaveEffect::NotApplied,
             "Freeing a transfer slot lost its closed effect identity");
      TaskFile::write(root, "small.txt", "small", {});
      for (const auto *id :
           {"released-read-0001", "released-read-0002", "released-read-0003"}) {
        owner.BeginDownload(id, FileTransferSource::Current, "small.txt");
        owner.ReleaseDownload(id);
      }
      owner.BeginUpload("empty1.bin", intent(owner.Read("empty1.bin"),
                                             "active-empty-0001", ""));
      owner.BeginUpload("empty2.bin", intent(owner.Read("empty2.bin"),
                                             "active-empty-0002", ""));
      rejects(
          [&] {
            owner.BeginUpload("empty3.bin", intent(owner.Read("empty3.bin"),
                                                   "active-empty-0003", ""));
          },
          "Active transfer record quota was ignored");
    }
    std::filesystem::remove_all(directory);
    std::cout << "Chunked workspace files: " << checks << " checks PASS\n";
  } catch (...) {
    std::filesystem::remove_all(directory);
    throw;
  }
}

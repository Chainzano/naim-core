#include "naim/execution/baseline_store.h"
#include "naim/execution/binary_codec.h"
#include "naim/execution/hands_workspace.h"
#include "naim/execution/workspace_file_protocol.h"
#include "naim/execution/workspace_task_host.h"
#include <fcntl.h>
#include <iostream>
#include <sys/file.h>
#include <thread>
#include <unistd.h>

using namespace naim::execution;
using namespace std::chrono_literals;
namespace {
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
struct Scratch {
  std::filesystem::path root;
  Scratch() {
    char pattern[] = "/tmp/naim-host-XXXXXX";
    const auto created = ::mkdtemp(pattern);
    if (!created)
      throw std::runtime_error("Cannot create task host fixture");
    root = std::filesystem::canonical(created);
  }
  ~Scratch() {
    // Revoke only this fixture's grants. A ready daemon outlives its Head.
    std::error_code error;
    for (const auto &entry :
         std::filesystem::recursive_directory_iterator(root, error)) {
      if (entry.path().filename() != "grant.json")
        continue;
      try {
        auto grant =
            Json::parse(TaskFile(entry.path().parent_path(), "grant.json", {})
                            .read_bytes(65536));
        grant["read"] = grant["write"] = false;
        TaskFile::write(entry.path().parent_path(), "grant.json", grant.dump(),
                        {});
      } catch (...) {
      }
    }
    const auto until = std::chrono::steady_clock::now() + 6s;
    for (;;) {
      bool live = false;
      for (const auto &entry :
           std::filesystem::recursive_directory_iterator(root, error)) {
        if (entry.path().filename() != "config.json.startup.json")
          continue;
        try {
          const auto state = Json::parse(
              TaskFile(entry.path().parent_path(), entry.path().filename(), {})
                  .read_bytes(65536));
          live |=
              state.at("state") == "ready" || state.at("state") == "starting";
        } catch (...) {
          live = true;
        }
      }
      if (!live || std::chrono::steady_clock::now() >= until)
        break;
      std::this_thread::sleep_for(30ms);
    }
    std::filesystem::remove_all(root, error);
  }
};
Json ready(WorkspaceTaskHost &host, const std::string &operation) {
  const auto until = std::chrono::steady_clock::now() + 10s;
  for (;;) {
    auto state = host.State(operation);
    if (state.at("status") != "creating") {
      expect(state.at("status") == "ok", state.dump().c_str());
      return state;
    }
    expect(std::chrono::steady_clock::now() < until,
           "Task creation did not finish");
    std::this_thread::sleep_for(30ms);
  }
}
} // namespace
int main(int argc, char **argv) {
  try {
    expect(argc == 3, "Supply the fixed service and protected sandbox helper");
    Scratch scratch;
    const auto source = scratch.root / "source";
    std::filesystem::create_directory(source);
    TaskFile::write(source, "original.txt", "original\r\n", {});
    WorkspaceTaskHostConfig config;
    config.private_state = scratch.root / "state";
    config.runtime_root = scratch.root / "rpc";
    config.bindings_directory = scratch.root / "bindings";
    config.principal = "host-check-owner";
    config.service_executable = argv[1];
    config.sandbox_launcher = argv[2];
    for (const auto *path :
         {"/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc/ld.so.cache"})
      if (std::filesystem::exists(path))
        config.public_runtime.emplace_back(path);
    const std::string operation = "host-create-operation-0001";
    std::string binding, session;
    {
      WorkspaceTaskHost host(config);
      const auto prepared = host.Prepare(source, ProcessResourceAccess::Change);
      expect(prepared.at("status") == "ok", "Task preparation failed");
      auto started = host.Create(source, prepared.at("sourceId"), operation,
                                 ProcessResourceAccess::Change, {});
      expect(started.at("status") == "creating",
             "Task creation was not asynchronous");
      const auto state = ready(host, operation);
      binding = state.at("taskBindingId");
      expect(host.Create(source, prepared.at("sourceId"), operation,
                         ProcessResourceAccess::Change, {})
                     .at("taskBindingId") == binding,
             "A repeated creation changed its task owner");
      bool changed = false;
      try {
        host.Create(source, prepared.at("sourceId"), operation,
                    ProcessResourceAccess::Observe, {});
      } catch (const std::exception &) {
        changed = true;
      }
      expect(changed, "A creation ID accepted another grant mode");
      expect(host.Cancel(operation).at("creationFinished"),
             "Cancelling creation revoked a ready task");
      HandsWorkspace owner(config.bindings_directory, config.principal, source);
      expect(owner.Current()->binding_id == binding,
             "The ready task was not published");
      session =
          owner
              .Call(binding, "process_start",
                    {{"operationId", "host-shell-operation-0001"},
                     {"taskId", operation},
                     {"executable", "/bin/sh"},
                     {"arguments",
                      {"-c", "test -t 0 && printf changed > "
                             "/workspace/original.txt; read line; printf '%s' "
                             "\"$line\" > /workspace/continued.txt"}},
                     {"directory", "."},
                     {"terminal", true},
                     {"rows", 24},
                     {"columns", 80}},
                    3s)
              .at("session")
              .at("sessionId");
      expect(owner
                 .Call(binding, "process_wait",
                       {{"sessionId", session}, {"timeoutMs", 50}}, 3s)
                 .at("waitTimedOut"),
             "The live PTY did not wait for input");
    }
    // A new Head instance must attach to the existing owner, not launch again.
    WorkspaceTaskHost restored(config);
    expect(restored.State(operation).at("taskBindingId") == binding,
           "Head restart lost its retained task");
    HandsWorkspace owner(config.bindings_directory, config.principal, source);
    expect(owner.Call(binding, "process_list", Json::object(), 3s)
                   .at("sessions")
                   .size() == 1,
           "Head restart duplicated the session");
    owner.Call(binding, "process_terminal_ordered_input",
               {{"sessionId", session},
                {"sequence", 1},
                {"input", {{"type", "paste"}, {"codepoints", {111, 107, 10}}}},
                {"timeoutMs", 1000}},
               3s);
    expect(owner.Call(binding, "process_wait",
                      {{"sessionId", session}, {"timeoutMs", 2000}}, 3s)
                   .at("session")
                   .at("exitCode") == 0,
           "The retained PTY did not finish");
    expect(owner.Call(binding, "file_read", {{"path", "original.txt"}}, 3s)
                   .at("file")
                   .at("contentBase64") == "Y2hhbmdlZA==",
           "Files and the terminal used different working copies");
    expect(owner.Call(binding, "file_read", {{"path", "continued.txt"}}, 3s)
                   .at("file")
                   .at("contentBase64") == "b2s=",
           "The retained PTY lost its input");
    expect(TaskFile(source, "original.txt", {}).read_bytes(64) ==
               "original\r\n",
           "Task execution changed the original source");
    const auto preview = restored.Preview(operation, binding, "original.txt");
    expect(
        preview.at("status") == "ok" && preview.at("changed") &&
            preview.at("original").at("state") == "matches_baseline" &&
            decode_binary_base64(preview.at("patchBase64").get<std::string>())
                    .find("+changed") != std::string::npos,
        "The task preview lost the baseline, binding or exact change");
    const auto added = restored.Preview(operation, binding, "continued.txt");
    expect(!added.at("beforeExists").get<bool>() && added.at("afterExists") &&
               added.at("original").at("state") == "matches_baseline",
           "A new task file did not have an absent starting version");
    bool wrong_binding = false;
    try {
      restored.Preview(operation, "another-binding", "original.txt");
    } catch (const std::exception &) {
      wrong_binding = true;
    }
    expect(wrong_binding, "A preview accepted another task binding");
    for (const auto *path : {"../original.txt", "/original.txt", "a/../b"}) {
      bool invalid_path = false;
      try {
        restored.Preview(operation, binding, path);
      } catch (const std::exception &) {
        invalid_path = true;
      }
      expect(invalid_path, "A preview accepted a non-exact task path");
    }
    const auto review_id =
        preview.at("applyReview").at("reviewId").get<std::string>();
    expect(
        restored.ApplyFile(operation, binding, review_id, false).at("effect") ==
                "applied" &&
            TaskFile(source, "original.txt", {}).read_bytes(64) == "changed",
        "Explicit source apply did not use the exact reviewed task bytes");
    const auto control = config.private_state /
                         workspace_file_content_sha256(config.principal) /
                         workspace_file_content_sha256(operation) / "control";
    BaselineStore baseline(control / "baselines");
    const auto original_sha = workspace_file_content_sha256("original\r\n");
    expect(baseline.Read(original_sha, 10, 64) == "original\r\n" &&
               restored.State(operation)
                       .at("baselineStoredBytes")
                       .get<std::uintmax_t>() > 0,
           "The private command changed or lost the retained starting version");
    TaskFile::write(source, "original.txt", "external edit\r\n", {});
    expect(
        restored.ApplyFile(operation, binding, review_id, true).at("effect") ==
                "applied" &&
            TaskFile(source, "original.txt", {}).read_bytes(64) ==
                "external edit\r\n",
        "The retained source apply receipt overwrote a later source change");
    expect(baseline.Read(original_sha, 10, 64) == "original\r\n",
           "An outside source edit changed the task baseline");
    expect(restored.Preview(operation, binding, "original.txt")
                   .at("original")
                   .at("state") == "changed",
           "The preview did not report an outside source conflict");
    const auto current_preview =
        restored.Preview(operation, binding, "original.txt", {}, true);
    expect(current_preview.at("comparison") == "original" &&
               decode_binary_base64(
                   current_preview.at("patchBase64").get<std::string>())
                       .find("-external edit") != std::string::npos &&
               restored.ApplyFile(operation, binding,
                                  current_preview.at("applyReview")
                                      .at("reviewId")
                                      .get<std::string>(),
                                  false)
                       .at("effect") == "applied",
           "An explicit current-original review could not resolve a source "
           "conflict");
    const auto original_grant =
        Json::parse(TaskFile(control, "grant.json", {}).read_bytes(65536));
    auto revoked = original_grant;
    revoked["read"] = false;
    TaskFile::write(control, "grant.json", revoked.dump(), {});
    bool read_revoked = false;
    try {
      restored.Preview(operation, binding, "original.txt");
    } catch (const std::exception &) {
      read_revoked = true;
    }
    expect(read_revoked, "The preview ignored a revoked read grant");
    TaskFile::write(control, "grant.json", original_grant.dump(), {});
    std::stop_source stopped;
    stopped.request_stop();
    TaskFilePolicy policy;
    policy.cancellation = stopped.get_token();
    const auto prepared =
        restored.Prepare(source, ProcessResourceAccess::Change);
    const std::string cancelled = "host-cancel-operation-0001";
    const std::string unseen = "host-unseen-operation-0001";
    expect(restored.Cancel(unseen).at("phase") == "cancelled" &&
               restored.State(unseen).at("phase") == "cancelled" &&
               restored.Create(source, prepared.at("sourceId"), unseen,
                               ProcessResourceAccess::Change, {})
                       .at("phase") == "cancelled",
           "A delayed task creation bypassed an unseen cancellation");
    restored.Create(source, prepared.at("sourceId"), cancelled,
                    ProcessResourceAccess::Change, policy);
    restored.Cancel(cancelled);
    expect(restored.State(cancelled).at("phase") == "cancelled",
           "Cancelled creation remained pending");
    expect(owner.Current()->binding_id == binding,
           "Cancelled creation replaced the retained task");
    const auto task_folder = control.parent_path();
    auto retained_record =
        Json::parse(TaskFile(task_folder, "record.json", {}).read_bytes(65536));
    retained_record["status"] = "creating";
    retained_record["phase"] = "starting";
    TaskFile::write(task_folder, "record.json", retained_record.dump(), {});
    const auto lease_path = task_folder / "worker.lock";
    const int lease = ::open(lease_path.c_str(), O_RDWR | O_CLOEXEC);
    expect(lease >= 0 && ::flock(lease, LOCK_EX | LOCK_NB) == 0,
           "Cannot hold the test creation lease");
    const auto active_creation = restored.State(operation);
    ::close(lease);
    expect(active_creation.at("status") == "creating",
           "Status recovery interrupted another live creation worker");
    const auto recovered = restored.State(operation);
    expect(recovered.at("status") == "ok" &&
               recovered.at("taskBindingId") == binding &&
               recovered.at("phase") == "ready" &&
               owner.Call(binding, "process_list", Json::object(), 3s)
                       .at("sessions")
                       .size() == 1,
           "Creation recovery restarted or replaced the existing owner");
    const std::string interrupted = "host-interrupted-copy-001";
    const auto interrupted_folder =
        task_folder.parent_path() / workspace_file_content_sha256(interrupted);
    std::filesystem::create_directories(interrupted_folder / "control");
    for (const auto &folder :
         {interrupted_folder, interrupted_folder / "control"})
      std::filesystem::permissions(folder, std::filesystem::perms::owner_all);
    auto partial = retained_record;
    partial["operationId"] = partial["taskId"] = interrupted;
    partial["phase"] = "copying";
    TaskFile::write(interrupted_folder, "record.json", partial.dump(), {});
    const auto failed_copy = restored.State(interrupted);
    expect(failed_copy.at("status") == "error" &&
               failed_copy.at("phase") == "failed" &&
               restored.State(interrupted).at("phase") == "failed",
           "An interrupted copy remained pending or restarted preparation");
    const auto revoked_partial =
        Json::parse(TaskFile(interrupted_folder / "control", "grant.json", {})
                        .read_bytes(65536));
    expect(revoked_partial.at("read") == false &&
               revoked_partial.at("write") == false,
           "Interrupted preparation retained an active grant");
    auto bounded_config = config;
    bounded_config.active_tasks = 1;
    WorkspaceTaskHost bounded(bounded_config);
    const std::string next = "host-next-operation-00001";
    expect(bounded.Create(source, prepared.at("sourceId"), next,
                          ProcessResourceAccess::Change, {})
                   .at("code") == "task_resource_limit",
           "A live task did not retain its execution slot");
    bool wrong_stop = false;
    try {
      bounded.Stop(operation, "another-task-binding-0001");
    } catch (const std::exception &) {
      wrong_stop = true;
    }
    expect(wrong_stop, "Another binding stopped the retained task");
    const auto closed = bounded.Stop(operation, binding);
    expect(closed.at("executionSlotReleased") == true &&
               bounded.Stop(operation, binding).at("stopped") == true &&
               bounded.State(operation).at("stopped") == true,
           "Confirmed task stop did not retain its closed execution state");
    expect(
        owner.Call(binding, "file_read", {{"path", "original.txt"}}, 3s)
                    .at("status") == "ok" &&
            bounded.Preview(operation, binding, "original.txt").at("status") ==
                "ok",
        "Stopping execution removed retained file readback");
    expect(bounded.Create(source, prepared.at("sourceId"), next,
                          ProcessResourceAccess::Change, {})
                   .at("status") == "creating",
           "A confirmed stop did not free the active task slot");
    ready(bounded, next);
    expect(bounded.Stop(next, bounded.State(next).at("taskBindingId"))
                   .at("executionSlotReleased") == true,
           "An empty task could not release its execution slot");
    std::cout << "Head task host: private copy, real PTY, retained owner, "
                 "identity and cancellation PASS\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

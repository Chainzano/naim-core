#include "naim/execution/linux_hands_task.h"
#include "naim/execution/hands_binding.h"
#include "naim/execution/process_protocol.h"
#include "naim/execution/workspace_file_protocol.h"

#include <atomic>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace naim::execution {
namespace {
bool within(const std::filesystem::path &path,
            const std::filesystem::path &root) {
  const auto relative = path.lexically_relative(root);
  if (path == root)
    return true;
  if (relative.empty() || relative.is_absolute())
    return false;
  for (const auto &part : relative)
    if (part == "..")
      return false;
  return true;
}
std::filesystem::path prepare(const LinuxHandsTaskConfig &config) {
  (void)hands_binding_id(config.principal, config.scope.task_id,
                         config.grant_id, config.source_id);
  if (config.principal.empty() || config.grant_id.empty() ||
      config.source_id.empty() ||
      config.principal.find('\0') != std::string::npos ||
      config.grant_id.find('\0') != std::string::npos ||
      config.private_state.native().find('\0') != std::string::npos ||
      !config.private_state.is_absolute() ||
      std::filesystem::is_symlink(
          std::filesystem::symlink_status(config.private_state)))
    throw std::invalid_argument(
        "Hands requires a principal, grant and private state");
  if (std::filesystem::create_directories(config.private_state))
    std::filesystem::permissions(config.private_state,
                                 std::filesystem::perms::owner_all);
  const auto state = std::filesystem::canonical(config.private_state);
  struct stat metadata{};
  if (::stat(state.c_str(), &metadata) != 0 || metadata.st_uid != ::geteuid() ||
      (metadata.st_mode & 0077) != 0 || within(state, config.scope.workspace) ||
      within(config.scope.workspace, state))
    throw std::invalid_argument(
        "Hands state and task data require separate private folders");
  for (const auto &mount : config.scope.runtime)
    if (within(state, std::filesystem::canonical(mount.source)) ||
        within(std::filesystem::canonical(mount.source), state))
      throw std::invalid_argument("A runtime mount cannot expose Hands state");
  Json runtime = Json::array();
  for (const auto &mount : config.scope.runtime)
    runtime.push_back({mount.source.string(), mount.destination.string()});
  const Json binding{
      {"version", 1},
      {"principal", config.principal},
      {"grantId", config.grant_id},
      {"sourceId", config.source_id},
      {"taskId", config.scope.task_id},
      {"workspace", config.scope.workspace.string()},
      {"launcher", config.scope.launcher.string()},
      {"runtime", runtime},
      {"environment", config.scope.environment},
      {"access", config.scope.access == ProcessResourceAccess::Observe
                     ? "observe"
                     : "change"},
      {"runtimeMs", config.scope.runtime_limit.count()}};
  if (binding.dump().size() > 256 * 1024)
    throw std::invalid_argument("The task binding exceeds its byte limit");
  if (TaskFile::exists(state, "binding.json", {})) {
    if (Json::parse(
            TaskFile(state, "binding.json", {}).read_bytes(256 * 1024)) !=
        binding)
      throw std::runtime_error(
          "The retained Hands state belongs to another task grant or runtime");
  } else {
    TaskFile::write(state, "binding.json", binding.dump(), {});
  }
  return state;
}
bool process_input(std::string_view operation) {
  return operation == "process_write" ||
         operation == "process_terminal_input" ||
         operation == "process_terminal_ordered_input" ||
         operation == "process_resize" || operation == "process_close_input";
}
LinuxHandsTask::Authority
checked_authority(LinuxHandsTask::Authority authority) {
  if (!authority)
    throw std::invalid_argument("Hands requires current Head authorization");
  return authority;
}
} // namespace

struct LinuxHandsTask::Impl {
  LinuxHandsTaskConfig config;
  Authority authority;
  LinuxSandbox sandbox;
  std::filesystem::path state;
  std::atomic<bool> stopped{false};
  std::mutex files_mutex, stop_mutex, effect_admission_mutex;
  WorkspaceFiles files;
  ProcessSessions processes;
  ProcessProtocol protocol;
  Impl(LinuxHandsTaskConfig settings, Authority guard)
      : config(std::move(settings)),
        authority(checked_authority(std::move(guard))), sandbox(config.scope),
        state(prepare(config)), stopped(TaskFile::exists(state, "stopped", {})),
        files(sandbox.Workspace(), state / "files", config.principal,
              TaskFilePolicy{{state}, {}, true}, config.file_limits),
        processes(
            state / "processes", config.principal,
            [this](const ProcessStartRequest &request) {
              if (stopped)
                throw std::runtime_error("The task execution scope is stopped");
              authority(config.scope.access == ProcessResourceAccess::Change);
              return sandbox.Admit(request);
            },
            config.process_limits),
        protocol(processes) {}
  Json Stop(bool persistent) {
    std::lock_guard stop_guard(stop_mutex);
    stopped = true;
    std::exception_ptr storage_error;
    if (persistent) {
      try {
        TaskFile::write(state, "stopped", "stopped\n", {});
      } catch (...) {
        storage_error = std::current_exception();
      }
    }
    Json results = Json::array();
    bool failed = false;
    for (const auto &session : processes.SessionIds(config.principal)) {
      try {
        results.push_back(protocol.Call(config.principal, "process_stop",
                                        {{"sessionId", session}}));
      } catch (const std::exception &error) {
        failed = true;
        results.push_back({{"sessionId", session}, {"error", error.what()}});
      }
    }
    // Calls admitted before stop can have an effect. Wait for their file owner
    // to leave its critical section; report receipts, never claim rollback.
    std::lock_guard file_guard(files_mutex);
    if (storage_error)
      std::rethrow_exception(storage_error);
    return {{"status", failed ? "partial" : "ok"},
            {"admissionClosed", true},
            {"sessions", results}};
  }
};

LinuxHandsTask::LinuxHandsTask(LinuxHandsTaskConfig config, Authority authority)
    : impl_(std::make_unique<Impl>(std::move(config), std::move(authority))) {}
LinuxHandsTask::~LinuxHandsTask() = default;
Json LinuxHandsTask::Shutdown() { return impl_->Stop(false); }
std::string LinuxHandsTask::BindingId() const {
  const auto &config = impl_->config;
  return hands_binding_id(config.principal, config.scope.task_id,
                          config.grant_id, config.source_id);
}
Json LinuxHandsTask::Call(const std::string &operation, const Json &request) {
  auto &owner = *impl_;
  if (!request.is_object())
    throw std::invalid_argument("Hands requires an object request");
  if (operation == "scope_stop") {
    if (!request.empty())
      throw std::invalid_argument("Task stop has no request fields");
    // The authenticated Head can always stop its bound task.
    return owner.Stop(true);
  }
  if (operation == "process_stop" || operation == "process_stop_scope")
    return owner.protocol.Call(owner.config.principal, operation, request);
  if (operation == "process_abandon_start") {
    if (request.at("taskId") != owner.config.scope.task_id)
      throw std::invalid_argument(
          "The launch identity belongs to another task");
    return owner.protocol.Call(owner.config.principal, operation, request);
  }
  if (operation == "scope_state") {
    if (!request.empty())
      throw std::invalid_argument("Scope state has no request fields");
    owner.authority(false);
    return {{"status", "ok"},
            {"bindingId", BindingId()},
            {"taskId", owner.config.scope.task_id},
            {"grantId", owner.config.grant_id},
            {"sourceId", owner.config.source_id},
            {"principal", owner.config.principal},
            {"stopped", owner.stopped.load()},
            {"processOwnerScopes", true},
            {"network", "broker_required"},
            {"platform", "linux"},
            {"defaultShell", "/bin/sh"},
            {"launcherVersion", owner.sandbox.LauncherVersion()},
            {"scopeAccess",
             owner.config.scope.access == ProcessResourceAccess::Change
                 ? "change"
                 : "observe"}};
  }
  if (is_process_session_operation(operation)) {
    std::unique_lock admission(owner.effect_admission_mutex, std::defer_lock);
    if (operation == "process_start")
      admission.lock();
    const bool input = process_input(operation) || operation == "process_start";
    if (input && owner.stopped)
      throw std::runtime_error("The task execution scope is stopped");
    owner.authority(input &&
                    owner.config.scope.access == ProcessResourceAccess::Change);
    return owner.protocol.Call(owner.config.principal, operation, request);
  }
  if (is_workspace_file_operation(operation)) {
    std::lock_guard file_guard(owner.files_mutex);
    const bool data_write =
        operation == "file_save" || operation == "file_upload_commit";
    std::unique_lock admission(owner.effect_admission_mutex, std::defer_lock);
    if (data_write)
      admission.lock();
    const bool cleanup =
        operation == "file_abandon" || operation == "file_upload_abort";
    const bool changing =
        workspace_file_operation_requires_write(operation) && !cleanup;
    if (changing && (owner.stopped || owner.config.scope.access ==
                                          ProcessResourceAccess::Observe))
      throw std::runtime_error("The task has no active file write grant");
    owner.authority(changing);
    if (data_write)
      owner.processes.RequireResolvedChangingEffects(owner.config.principal);
    return workspace_file_operation(owner.files, operation, request);
  }
  throw std::invalid_argument("Unknown Hands task operation");
}
} // namespace naim::execution

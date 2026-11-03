#include "naim/execution/workspace_task_host.h"
#include "naim/execution/baseline_store.h"
#include "naim/execution/binary_codec.h"
#include "naim/execution/buffer_diff.h"
#include "naim/execution/hands_workspace.h"
#include "naim/execution/reviewed_file_changes.h"
#include "naim/execution/workspace_file_protocol.h"
#include <atomic>
#include <cerrno>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#if defined(__linux__)
#include "naim/execution/detail/task_file_descriptor.h"
#include "naim/execution/linux_sandbox.h"
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace naim::execution {
namespace {
#if defined(__linux__)
using namespace std::chrono_literals;
void identifier(const std::string &id) {
  if (id.size() < 16 || id.size() > 128 ||
      id.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") !=
          std::string::npos)
    throw std::invalid_argument("Task creation needs an exact operation ID");
}
void private_directory(const std::filesystem::path &path) {
  if (!path.is_absolute() || path != path.lexically_normal() ||
      path.native().find('\0') != std::string::npos)
    throw std::invalid_argument("Task storage needs real absolute folders");
  if (std::filesystem::create_directories(path))
    std::filesystem::permissions(path, std::filesystem::perms::owner_all);
  struct stat state{};
  if (::lstat(path.c_str(), &state) != 0 || !S_ISDIR(state.st_mode) ||
      state.st_uid != ::geteuid() || (state.st_mode & 0077) != 0 ||
      std::filesystem::canonical(path) != path)
    throw std::runtime_error("Task storage must use private owner folders");
}
class RecordLock final {
public:
  explicit RecordLock(const std::filesystem::path &path, bool wait = true)
      : file_(::open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
                     0600)) {
    struct stat metadata{};
    if (file_.value < 0 || ::fstat(file_.value, &metadata) != 0 ||
        !S_ISREG(metadata.st_mode) || metadata.st_uid != ::geteuid() ||
        metadata.st_nlink != 1 || (metadata.st_mode & 0077) != 0)
      throw std::runtime_error(
          "The task creation record is locked or unavailable");
    if (::flock(file_.value, LOCK_EX | (wait ? 0 : LOCK_NB)) != 0) {
      if (!wait && (errno == EWOULDBLOCK || errno == EAGAIN))
        return;
      throw std::runtime_error("The task creation record lock is unavailable");
    }
    owned_ = true;
  }
  explicit operator bool() const { return owned_; }

private:
  detail::TaskFileDescriptor file_;
  bool owned_ = false;
};
const char *access_name(ProcessResourceAccess access) {
  if (access == ProcessResourceAccess::Observe)
    return "observe";
  if (access == ProcessResourceAccess::Change)
    return "change";
  throw std::invalid_argument("Invalid task resource access");
}
Json closed_creation(const std::string &id) {
  return {
      {"status", "error"},
      {"phase", "cancelled"},
      {"operationId", id},
      {"message",
       "Task creation is closed. A delayed request cannot create this task."}};
}
#endif
} // namespace
struct WorkspaceTaskHost::Impl {
  WorkspaceTaskHostConfig config;
#if defined(__linux__)
  std::filesystem::path root;
  std::mutex workers_mutex;
  std::map<std::string, std::jthread> workers;
  std::map<std::string, std::shared_ptr<std::atomic<bool>>> completed;
  std::map<std::string, std::string> worker_errors;
  explicit Impl(WorkspaceTaskHostConfig settings)
      : config(std::move(settings)) {
    if (config.principal.empty() ||
        config.principal.find('\0') != std::string::npos ||
        !config.active_tasks || !config.service_executable.is_absolute() ||
        !config.sandbox_launcher.is_absolute() ||
        !config.git_executable.is_absolute() ||
        config.copy_limits.total_bytes >
            std::numeric_limits<std::uintmax_t>::max() - 64ULL * 1024 * 1024)
      throw std::invalid_argument(
          "Task creation requires trusted Head settings");
    private_directory(config.private_state);
    private_directory(config.runtime_root);
    if (config.runtime_root.native().size() + 36 >
        sizeof(sockaddr_un::sun_path))
      throw std::invalid_argument(
          "Select a shorter private execution socket folder");
    root =
        config.private_state / workspace_file_content_sha256(config.principal);
    private_directory(root);
  }
  ~Impl() {
    for (auto &[id, worker] : workers) {
      (void)id;
      worker.request_stop();
    }
    for (auto &[id, worker] : workers) {
      (void)id;
      if (worker.joinable())
        worker.join();
    }
  }
  void reap_workers() {
    std::lock_guard lock(workers_mutex);
    for (auto worker = workers.begin(); worker != workers.end();) {
      if (!completed.at(worker->first)->load(std::memory_order_acquire)) {
        ++worker;
        continue;
      }
      // Completion is set after the worker's last shared-state access.
      // Joining here cannot wait for another acquisition of workers_mutex.
      completed.erase(worker->first);
      worker = workers.erase(worker);
    }
  }
  std::filesystem::path directory(const std::string &id) const {
    identifier(id);
    return root / workspace_file_content_sha256(id);
  }
  Json read(const std::filesystem::path &folder) const {
    auto record =
        Json::parse(TaskFile(folder, "record.json", {}).read_bytes(65536));
    if (record.at("version") != 1 || record.at("principal") != config.principal)
      throw std::runtime_error("This task record belongs to another owner");
    return record;
  }
  void save(const std::filesystem::path &folder, const Json &record) {
    TaskFile::write(folder, "record.json", record.dump(), {});
  }
  Json public_state(const Json &record) const {
    Json result{{"status", record.at("status")},
                {"phase", record.at("phase")},
                {"operationId", record.at("operationId")},
                {"sourceId", record.at("sourceId")},
                {"sourceRoot", record.at("sourceRoot")},
                {"scopeAccess", record.at("access")},
                {"taskId", record.at("taskId")},
                {"taskBindingId", record.at("bindingId")},
                {"message", record.value("message", std::string{})}};
    if (record.contains("bytes"))
      result["bytes"] = record.at("bytes");
    if (record.contains("unavailableEntries"))
      result["unavailableEntries"] = record.at("unavailableEntries");
    if (record.contains("baselineStoredBytes"))
      result["baselineStoredBytes"] = record.at("baselineStoredBytes");
    if (record.contains("cleanupPending"))
      result["cleanupPending"] = record.at("cleanupPending");
    return result;
  }
  Json grant(const Json &record, bool active) const {
    return {{"principal", config.principal},
            {"taskId", record.at("taskId")},
            {"grantId", record.at("grantId")},
            {"sourceId", record.at("sourceId")},
            {"read", active},
            {"write", active && record.at("access") == "change"}};
  }
  void require_read(const Json &record, const std::string &binding) const {
    const auto current = Json::parse(
        TaskFile(directory(record.at("operationId").get<std::string>()),
                 "control/grant.json", {})
            .read_bytes(65536));
    if (record.at("status") != "ok" || record.at("bindingId") != binding ||
        current.at("principal") != config.principal ||
        current.at("taskId") != record.at("taskId") ||
        current.at("grantId") != record.at("grantId") ||
        current.at("sourceId") != record.at("sourceId") ||
        !current.at("read").get<bool>())
      throw std::runtime_error("This task has no current read grant");
  }
  void cancelled(const std::filesystem::path &folder, std::stop_token stop) {
    if (stop.stop_requested() || TaskFile::exists(folder, "cancelled", {}))
      throw std::runtime_error("Task creation was cancelled");
  }
  void create(const std::filesystem::path &folder, TaskFilePolicy source_policy,
              std::stop_token stop) {
    auto record = read(folder);
    const auto control = folder / "control";
    bool owner_attempted = false;
    try {
      cancelled(folder, stop);
      source_policy.protected_paths.push_back(config.private_state);
      source_policy.protected_paths.push_back(config.runtime_root);
      std::stop_source combined;
      std::stop_callback host_stop(stop, [&] { combined.request_stop(); });
      std::stop_callback caller_stop(source_policy.cancellation,
                                     [&] { combined.request_stop(); });
      source_policy.cancellation = combined.get_token();
      auto copy = create_task_copy(record.at("sourceRoot").get<std::string>(),
                                   folder / "work", "/workspace", source_policy,
                                   config.copy_limits);
      {
        const RecordLock lock(folder / "record.lock");
        cancelled(folder, combined.get_token());
        record["phase"] = "baseline";
        record["message"] = "Retaining the starting file versions";
        save(folder, record);
      }
      BaselineStoragePolicy baseline_policy;
      baseline_policy.file_bytes = config.copy_limits.file_bytes;
      baseline_policy.compressed_bytes =
          config.copy_limits.total_bytes + 64ULL * 1024 * 1024;
      baseline_policy.reserve_bytes = config.copy_limits.reserve_bytes;
      baseline_policy.cancellation = combined.get_token();
      BaselineStore baseline(control / "baselines", baseline_policy);
      for (const auto &entry : copy.entries) {
        cancelled(folder, combined.get_token());
        if (entry.at("kind") != "file")
          continue;
        const auto path = std::filesystem::path(
            decode_binary_base64(entry.at("pathBase64").get<std::string>()));
        baseline.Capture(TaskFile(folder / "work", path, {}),
                         entry.at("sha256").get<std::string>(),
                         entry.at("size").get<std::uintmax_t>());
      }
      record["baselineStoredBytes"] = baseline.StoredBytes();
      TaskFile::write(control, "manifest.json", copy.entries.dump(), {});
      cancelled(folder, combined.get_token());
      HandsWorkspace bindings(config.bindings_directory, config.principal,
                              record.at("sourceRoot").get<std::string>());
      if (bindings.SourceId() != record.at("sourceId").get<std::string>())
        throw std::runtime_error(
            "The source folder changed before task admission");
      const auto socket_folder =
          config.runtime_root /
          record.at("bindingId").get<std::string>().substr(0, 32);
      private_directory(socket_folder);
      const auto endpoint = socket_folder / "rpc";
      Json runtime = Json::array();
      for (const auto &path : config.public_runtime)
        runtime.push_back(
            {{"source", path.string()}, {"destination", path.string()}});
      Json service{{"version", 1},
                   {"principal", config.principal},
                   {"grantId", record.at("grantId")},
                   {"taskId", record.at("taskId")},
                   {"sourceId", record.at("sourceId")},
                   {"bindingId", record.at("bindingId")},
                   {"privateState", (folder / "hands").string()},
                   {"workspace", (folder / "work").string()},
                   {"endpoint", endpoint.string()},
                   {"headUid", ::geteuid()},
                   {"authorizationFile", (control / "grant.json").string()},
                   {"launcher", config.sandbox_launcher.string()},
                   {"access", record.at("access")},
                   {"runtimeLimitMs", 0},
                   {"runtime", runtime},
                   {"environment",
                    {{"PATH", "/usr/bin:/bin"},
                     {"HOME", "/home/task"},
                     {"TMPDIR", "/tmp"},
                     {"TERM", "xterm-256color"},
                     {"LC_ALL", "C.UTF-8"}}}};
      TaskFile::write(control, "config.json", service.dump(), {});
      {
        const RecordLock lock(folder / "record.lock");
        cancelled(folder, combined.get_token());
        record["phase"] = "starting";
        record["endpoint"] = endpoint.string();
        record["bytes"] = copy.bytes;
        record["unavailableEntries"] = copy.unavailable_entries;
        TaskFile::write(control, "grant.json", grant(record, true).dump(), {});
        save(folder, record);
      }
      // This is a fixed trusted bootstrap, never a model-selected process.
      ProcessLaunch launch;
      launch.executable = config.service_executable;
      launch.arguments = {"daemon", (control / "config.json").string()};
      launch.working_directory = control;
      launch.output_path = control / "bootstrap.output";
      launch.output_capacity = 65536;
      launch.runtime_limit = 3s;
      launch.environment = {{"PATH", "/usr/bin:/bin"}, {"LC_ALL", "C.UTF-8"}};
      owner_attempted = true;
      ProcessSession bootstrap(launch);
      if (bootstrap.Wait(4s).exit_code != 0)
        throw std::runtime_error("The execution owner bootstrap failed");
      const auto until = std::chrono::steady_clock::now() + 6s;
      Json scope;
      for (;;) {
        cancelled(folder, combined.get_token());
        if (TaskFile::exists(control, "config.json.startup.json", {})) {
          const auto startup =
              Json::parse(TaskFile(control, "config.json.startup.json", {})
                              .read_bytes(65536));
          if (startup.at("bindingId") != record.at("bindingId"))
            throw std::runtime_error(
                "The startup result belongs to another task");
          if (startup.at("state") == "failed")
            throw std::runtime_error(startup.at("message").get<std::string>());
        }
        try {
          scope =
              LocalHandsClient(endpoint, ::geteuid(), record.at("bindingId"))
                  .Call("scope_state", Json::object(), 500ms);
          break;
        } catch (const std::exception &) {
          if (std::chrono::steady_clock::now() >= until)
            throw std::runtime_error(
                "The execution owner did not become available");
          std::this_thread::sleep_for(50ms);
        }
      }
      if (scope.at("principal") != config.principal ||
          scope.at("taskId") != record.at("taskId") ||
          scope.at("grantId") != record.at("grantId") ||
          scope.at("sourceId") != record.at("sourceId"))
        throw std::runtime_error(
            "The execution owner returned another source or grant");
      {
        const RecordLock lock(folder / "record.lock");
        cancelled(folder, combined.get_token());
        bindings.Publish({record.at("bindingId"), record.at("taskId"),
                          record.at("grantId"), record.at("sourceId"), endpoint,
                          static_cast<std::uint64_t>(::geteuid())});
        record["status"] = "ok";
        record["phase"] = "ready";
        record["message"] = "The private coding task is ready";
        save(folder, record);
      }
    } catch (const std::exception &error) {
      bool cleanup_pending = owner_attempted;
      if (!owner_attempted) {
        // No owner or process can hold an unpublished preparation copy.
        for (const auto &path : {folder / "work", control / "baselines"}) {
          std::error_code cleanup;
          std::filesystem::remove_all(path, cleanup);
          cleanup_pending |= static_cast<bool>(cleanup);
        }
      }
      const RecordLock lock(folder / "record.lock");
      record["status"] = "error";
      record["phase"] =
          stop.stop_requested() || TaskFile::exists(folder, "cancelled", {})
              ? "cancelled"
              : "failed";
      record["message"] = error.what();
      record["cleanupPending"] = cleanup_pending;
      if (!owner_attempted && !cleanup_pending) {
        record["baselineStoredBytes"] = 0;
        record["bytes"] = 0;
      }
      TaskFile::write(control, "grant.json", grant(record, false).dump(), {});
      save(folder, record);
    }
  }
#else
  explicit Impl(WorkspaceTaskHostConfig settings)
      : config(std::move(settings)) {}
#endif
};
WorkspaceTaskHost::WorkspaceTaskHost(WorkspaceTaskHostConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}
WorkspaceTaskHost::~WorkspaceTaskHost() = default;
Json WorkspaceTaskHost::Prepare(const std::filesystem::path &source,
                                ProcessResourceAccess access) {
#if defined(__linux__)
  auto &host = *impl_;
  HandsWorkspace bindings(host.config.bindings_directory, host.config.principal,
                          source);
  if (!std::filesystem::is_regular_file(host.config.service_executable) ||
      !std::filesystem::is_regular_file(host.config.sandbox_launcher))
    return {{"status", "unavailable"},
            {"message", "Install the native execution owner on this device"}};
  return {{"status", "ok"},
          {"sourceId", bindings.SourceId()},
          {"sourceRoot", std::filesystem::canonical(source).string()},
          {"scopeAccess", access_name(access)},
          {"policy",
           {{"copyFileBytes", host.config.copy_limits.file_bytes},
            {"copyTotalBytes", host.config.copy_limits.total_bytes},
            {"baselineStorageBytes",
             host.config.copy_limits.total_bytes + 64ULL * 1024 * 1024},
            {"freeDiskReserveBytes", host.config.copy_limits.reserve_bytes},
            {"activeTasks", host.config.active_tasks},
            {"network", "broker_required"}}}};
#else
  (void)source;
  (void)access;
  return {{"status", "unavailable"},
          {"message", "Native task creation is unavailable on this owner"}};
#endif
}
Json WorkspaceTaskHost::Create(const std::filesystem::path &source,
                               const std::string &expected_source_id,
                               const std::string &operation_id,
                               ProcessResourceAccess access,
                               TaskFilePolicy source_policy) {
#if defined(__linux__)
  auto &host = *impl_;
  host.reap_workers();
  const auto prepared = Prepare(source, access);
  if (prepared.at("status") != "ok")
    return prepared;
  if (prepared.at("sourceId") != expected_source_id)
    throw std::runtime_error(
        "The source folder changed after task preparation");
  const auto folder = host.directory(operation_id);
  const RecordLock admission(host.root / "admission.lock");
  private_directory(folder);
  const RecordLock lock(folder / "record.lock");
  if (TaskFile::exists(folder, "cancelled", {}) &&
      !TaskFile::exists(folder, "record.json", {}))
    return closed_creation(operation_id);
  if (TaskFile::exists(folder, "record.json", {})) {
    const auto old = host.read(folder);
    if (old.at("sourceId") != expected_source_id ||
        old.at("sourceRoot") != prepared.at("sourceRoot") ||
        old.at("access") != access_name(access))
      throw std::runtime_error(
          "The task operation ID was reused with another source or grant");
    return host.public_state(old);
  }
  std::size_t active = 0;
  for (const auto &entry : std::filesystem::directory_iterator(host.root))
    if (entry.is_directory() &&
        TaskFile::exists(entry.path(), "record.json", {})) {
      const auto record = host.read(entry.path());
      if (record.at("status") == "creating" ||
          (record.at("status") == "ok" && record.at("phase") != "stopped"))
        ++active;
    }
  if (active >= host.config.active_tasks)
    return {
        {"status", "error"},
        {"code", "task_resource_limit"},
        {"message", "Close an existing coding task before opening another"}};
  // Acquire before publishing the record. A second Head can then distinguish
  // an active copy worker from an interrupted record without starting work.
  auto lease = std::make_shared<RecordLock>(folder / "worker.lock");
  private_directory(folder / "control");
  const auto grant_id = workspace_file_content_sha256(
      Json::array({host.config.principal, operation_id, expected_source_id})
          .dump());
  const auto binding = hands_binding_id(host.config.principal, operation_id,
                                        grant_id, expected_source_id);
  Json record{{"version", 1},
              {"principal", host.config.principal},
              {"operationId", operation_id},
              {"taskId", operation_id},
              {"grantId", grant_id},
              {"bindingId", binding},
              {"sourceId", expected_source_id},
              {"sourceRoot", prepared.at("sourceRoot")},
              {"access", access_name(access)},
              {"status", "creating"},
              {"phase", "copying"},
              {"message", "Preparing a private working copy"}};
  host.save(folder, record);
  TaskFile::write(folder / "control", "grant.json",
                  host.grant(record, false).dump(), {});
  std::lock_guard workers(host.workers_mutex);
  auto finished = std::make_shared<std::atomic<bool>>(false);
  host.completed.emplace(operation_id, finished);
  host.workers.emplace(
      operation_id, std::jthread([&host, folder, operation_id, lease, finished,
                                  policy = std::move(source_policy)](
                                     std::stop_token stop) mutable {
        (void)lease;
        try {
          host.create(folder, std::move(policy), stop);
        } catch (const std::exception &error) {
          // A failed private journal must not terminate the
          // Head process.
          std::lock_guard errors(host.workers_mutex);
          host.worker_errors[operation_id] = error.what();
        }
        finished->store(true, std::memory_order_release);
      }));
  return host.public_state(record);
#else
  (void)source;
  (void)expected_source_id;
  (void)operation_id;
  (void)access;
  (void)source_policy;
  return {{"status", "unavailable"},
          {"message", "Native task creation is unavailable on this owner"}};
#endif
}
Json WorkspaceTaskHost::State(const std::string &operation_id) {
#if defined(__linux__)
  auto &host = *impl_;
  host.reap_workers();
  identifier(operation_id);
  {
    std::lock_guard errors(host.workers_mutex);
    if (const auto error = host.worker_errors.find(operation_id);
        error != host.worker_errors.end())
      return {{"status", "error"},
              {"phase", "failed"},
              {"code", "task_state_unavailable"},
              {"operationId", operation_id},
              {"message", error->second}};
  }
  const auto folder = host.directory(operation_id);
  if (std::filesystem::is_directory(folder) &&
      TaskFile::exists(folder, "cancelled", {}) &&
      !TaskFile::exists(folder, "record.json", {}))
    return closed_creation(operation_id);
  auto record = host.read(folder);
  if (record.at("status") == "creating") {
    const RecordLock lease(folder / "worker.lock", false);
    if (!lease)
      return host.public_state(record);
    const RecordLock lock(folder / "record.lock");
    record = host.read(folder);
    if (record.at("status") == "creating") {
      const bool owner_attempted = record.at("phase") == "starting";
      try {
        if (TaskFile::exists(folder, "cancelled", {}) || !owner_attempted)
          throw std::runtime_error(
              "The task preparation was interrupted. Create a new task after "
              "reviewing its source.");
        const auto scope =
            LocalHandsClient(record.at("endpoint"), ::geteuid(),
                             record.at("bindingId"))
                .Call("scope_state", Json::object(), std::chrono::seconds(3));
        if (scope.at("principal") != host.config.principal ||
            scope.at("taskId") != record.at("taskId") ||
            scope.at("grantId") != record.at("grantId") ||
            scope.at("sourceId") != record.at("sourceId") ||
            scope.at("stopped") != false)
          throw std::runtime_error(
              "The retained task owner does not match this creation");
        HandsWorkspace bindings(host.config.bindings_directory,
                                host.config.principal,
                                record.at("sourceRoot").get<std::string>());
        bindings.Publish({record.at("bindingId"), record.at("taskId"),
                          record.at("grantId"), record.at("sourceId"),
                          record.at("endpoint").get<std::string>(),
                          static_cast<std::uint64_t>(::geteuid())});
        record["status"] = "ok";
        record["phase"] = "ready";
        record["message"] = "Recovered the existing private task owner. No "
                            "process was restarted.";
      } catch (const std::exception &error) {
        TaskFile::write(folder / "control", "grant.json",
                        host.grant(record, false).dump(), {});
        record["status"] = "error";
        record["phase"] =
            TaskFile::exists(folder, "cancelled", {}) ? "cancelled" : "failed";
        record["message"] = error.what();
        record["cleanupPending"] = owner_attempted;
        record["interrupted"] = true;
      }
      host.save(folder, record);
    }
  }
  auto result = host.public_state(record);
  if (record.at("status") == "ok") {
    const auto scope =
        LocalHandsClient(record.at("endpoint"), ::geteuid(),
                         record.at("bindingId"))
            .Call("scope_state", Json::object(), std::chrono::seconds(3));
    for (const auto &[key, value] : scope.items())
      result[key] = value;
    result["taskBindingId"] = record.at("bindingId");
  }
  return result;
#else
  (void)operation_id;
  return {{"status", "unavailable"},
          {"message", "Native task creation is unavailable on this owner"}};
#endif
}
Json WorkspaceTaskHost::Cancel(const std::string &operation_id) {
#if defined(__linux__)
  auto &host = *impl_;
  const auto folder = host.directory(operation_id);
  const RecordLock admission(host.root / "admission.lock");
  private_directory(folder);
  Json result;
  {
    const RecordLock lock(folder / "record.lock");
    if (!TaskFile::exists(folder, "record.json", {})) {
      TaskFile::write(folder, "cancelled", "cancelled\n", {});
      return closed_creation(operation_id);
    }
    auto record = host.read(folder);
    if (record.at("status") == "ok") {
      result = host.public_state(record);
      result["creationFinished"] = true;
      result["message"] =
          "Task creation completed. Use its task stop controls.";
      return result;
    }
    TaskFile::write(folder, "cancelled", "cancelled\n", {});
    TaskFile::write(folder / "control", "grant.json",
                    host.grant(record, false).dump(), {});
    record["status"] = "error";
    record["phase"] = "cancelled";
    record["message"] =
        "Task creation is cancelled. The original project was not changed.";
    host.save(folder, record);
    result = host.public_state(record);
  }
  std::lock_guard lock(host.workers_mutex);
  if (const auto found = host.workers.find(operation_id);
      found != host.workers.end())
    found->second.request_stop();
  return result;
#else
  (void)operation_id;
  return {{"status", "unavailable"},
          {"message", "Native task creation is unavailable on this owner"}};
#endif
}
Json WorkspaceTaskHost::Stop(const std::string &operation_id,
                             const std::string &binding_id) {
#if defined(__linux__)
  auto &host = *impl_;
  const auto folder = host.directory(operation_id);
  const RecordLock lock(folder / "record.lock");
  auto record = host.read(folder);
  if (record.at("status") != "ok" || record.at("bindingId") != binding_id)
    throw std::runtime_error(
        "Select the retained ready task before stopping it");
  const auto stopped =
      LocalHandsClient(record.at("endpoint"), ::geteuid(), binding_id)
          .Call("scope_stop", Json::object(), std::chrono::seconds(30));
  bool confirmed = stopped.value("status", std::string{}) == "ok" &&
                   stopped.value("admissionClosed", false) &&
                   stopped.contains("sessions") &&
                   stopped.at("sessions").is_array();
  if (confirmed)
    for (const auto &session : stopped.at("sessions"))
      if (!session.contains("session") ||
          (session.at("session").value("disposition", std::string{}) !=
               "finished" &&
           session.at("session").value("disposition", std::string{}) !=
               "not_started"))
        confirmed = false;
  if (confirmed) {
    record["phase"] = "stopped";
    record["message"] = "Task execution is stopped. Files and historical "
                        "receipts are retained.";
    host.save(folder, record);
  }
  auto result = host.public_state(record);
  result["status"] = confirmed ? "ok" : "partial";
  result["stopped"] = confirmed;
  result["executionSlotReleased"] = confirmed;
  result["stopResult"] = stopped;
  return result;
#else
  (void)operation_id;
  (void)binding_id;
  return {{"status", "unavailable"},
          {"message", "Native task ownership is unavailable on this owner"}};
#endif
}
Json WorkspaceTaskHost::Preview(const std::string &operation_id,
                                const std::string &binding_id,
                                const std::filesystem::path &path,
                                TaskFilePolicy source_policy,
                                bool compare_original) {
#if defined(__linux__)
  auto &host = *impl_;
  if (path.empty() || path.is_absolute() || path != path.lexically_normal() ||
      path.native().find('\0') != std::string::npos || *path.begin() == ".." ||
      path == ".")
    throw std::invalid_argument("Select an exact relative task file path");
  const auto folder = host.directory(operation_id);
  const auto record = host.read(folder);
  const auto control = folder / "control";
  const auto require_read = [&] {
    host.require_read(record, binding_id);
    if (source_policy.cancellation.stop_requested())
      throw std::runtime_error("Task preview was cancelled");
  };
  require_read();
  BufferDiffPolicy policy;
  policy.cancellation = source_policy.cancellation;
  const auto manifest = Json::parse(
      TaskFile(control, "manifest.json", {}).read_bytes(32ULL * 1024 * 1024));
  FileVersion before{"absent", "", false};
  unsigned before_mode = 0;
  for (const auto &entry : manifest) {
    if (decode_binary_base64(entry.at("pathBase64").get<std::string>()) !=
        path.native())
      continue;
    if (entry.at("kind") != "file")
      return {{"status", "unavailable"},
              {"code", "diff_file_kind"},
              {"message", "This preview requires a regular file"}};
    const auto size = entry.at("size").get<std::uintmax_t>();
    if (size > policy.input_bytes)
      return {{"status", "unavailable"},
              {"code", "diff_input_limit"},
              {"message", "This file exceeds the preview size limit"}};
    before.revision = entry.at("sha256").get<std::string>();
    before.bytes = BaselineStore(control / "baselines")
                       .Read(before.revision, size, policy.input_bytes);
    before.exists = true;
    before_mode = entry.at("mode").get<unsigned>();
    break;
  }
  FileVersion after{"absent", "", false};
  unsigned after_mode = 0;
  if (TaskFile::exists(folder / "work", path, {})) {
    const TaskFile file(folder / "work", path, {});
    after.bytes = file.read_bytes(policy.input_bytes);
    after.revision = workspace_file_content_sha256(after.bytes);
    after.exists = true;
    after_mode = file.mode();
  }
  // The original is a separate observation, never a fallback for task bytes.
  Json original{{"state", "unavailable"}};
  std::unique_ptr<ReviewedFileChanges> changes;
  std::optional<FileVersion> original_version;
  source_policy.protected_paths.push_back(host.config.private_state);
  source_policy.protected_paths.push_back(host.config.runtime_root);
  try {
    HandsWorkspace source(host.config.bindings_directory, host.config.principal,
                          record.at("sourceRoot").get<std::string>());
    if (source.SourceId() == record.at("sourceId").get<std::string>()) {
      changes = std::make_unique<ReviewedFileChanges>(
          record.at("sourceRoot").get<std::string>(), control / "source-apply",
          host.config.principal, binding_id, source_policy);
      original_version = changes->Read(path);
      const bool matches =
          original_version->exists == before.exists &&
          original_version->bytes == before.bytes &&
          (!before.exists || original_version->permissions == before_mode);
      original = {{"state", matches ? "matches_baseline" : "changed"}};
    } else {
      original["state"] = "source_replaced";
    }
  } catch (const std::exception &error) {
    // A missing or inaccessible original does not hide retained task changes.
    original["message"] = error.what();
  }
  if (compare_original) {
    if (!original_version)
      return {{"status", "unavailable"},
              {"code", "original_unavailable"},
              {"message",
               original.value(
                   "message",
                   std::string("The original is unavailable for comparison"))}};
    before = *original_version;
    before_mode = before.permissions.value_or(0);
  }
  const auto previews = control / "previews";
  private_directory(previews);
  std::string pattern = (previews / "capture-XXXXXX").string();
  const auto created = ::mkdtemp(pattern.data());
  if (!created)
    throw std::runtime_error("Cannot allocate private preview storage");
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } cleanup{created};
  const auto admit = [&](const ProcessLaunch &proposed) {
    require_read();
    LinuxSandboxScope scope;
    scope.task_id = operation_id;
    scope.launcher = host.config.sandbox_launcher;
    scope.workspace = proposed.working_directory;
    scope.access = ProcessResourceAccess::Observe;
    scope.environment = proposed.environment;
    scope.runtime_limit = proposed.runtime_limit;
    for (const auto &mount : host.config.public_runtime)
      scope.runtime.push_back({mount, mount});
    ProcessStartRequest request;
    request.task_id = operation_id;
    request.operation_id = "task-buffer-preview-0001";
    request.executable = proposed.executable;
    request.arguments = proposed.arguments;
    request.working_directory = ".";
    return LinuxSandbox(std::move(scope)).Admit(request);
  };
  auto result = compare_buffer_versions(cleanup.path / "buffers",
                                        host.config.git_executable, before,
                                        after, admit, policy);
  require_read();
  result["taskBindingId"] = binding_id;
  result["pathBase64"] = encode_binary_base64(path.native());
  result["beforeMode"] = before_mode;
  result["afterMode"] = after_mode;
  result["modeChanged"] = before_mode != after_mode;
  if (result.at("status") == "ok" &&
      (result.at("changed").get<bool>() || before_mode != after_mode) &&
      changes && original_version &&
      (compare_original || original.at("state") == "matches_baseline")) {
    after.permissions =
        after.exists ? std::optional<unsigned>(after_mode) : std::nullopt;
    result["applyReview"] = changes->Prepare(path, *original_version, after);
  }
  result["original"] = std::move(original);
  result["comparison"] = compare_original ? "original" : "task_start";
  return result;
#else
  (void)operation_id;
  (void)binding_id;
  (void)path;
  (void)source_policy;
  (void)compare_original;
  return {{"status", "unavailable"},
          {"message", "Native task preview is unavailable on this owner"}};
#endif
}
Json WorkspaceTaskHost::ApplyFile(const std::string &operation_id,
                                  const std::string &binding_id,
                                  const std::string &review_id, bool check,
                                  TaskFilePolicy source_policy) {
#if defined(__linux__)
  auto &host = *impl_;
  const auto folder = host.directory(operation_id);
  const auto record = host.read(folder);
  host.require_read(record, binding_id);
  HandsWorkspace source(host.config.bindings_directory, host.config.principal,
                        record.at("sourceRoot").get<std::string>());
  if (source.SourceId() != record.at("sourceId").get<std::string>())
    throw std::runtime_error("The original source was replaced");
  source_policy.protected_paths.push_back(host.config.private_state);
  source_policy.protected_paths.push_back(host.config.runtime_root);
  ReviewedFileChanges changes(record.at("sourceRoot").get<std::string>(),
                              folder / "control/source-apply",
                              host.config.principal, binding_id,
                              std::move(source_policy));
  return check ? changes.Check(review_id) : changes.Apply(review_id);
#else
  (void)operation_id;
  (void)binding_id;
  (void)review_id;
  (void)check;
  (void)source_policy;
  return {
      {"status", "unavailable"},
      {"message", "Native source application is unavailable on this owner"}};
#endif
}
} // namespace naim::execution

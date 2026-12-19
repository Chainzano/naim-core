#include "naim/host/backend/local_db_hostd_backend.h"
#include "naim/host/state_apply/hostd_assignment_service.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <sqlite3.h>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace naim::hostd;
using Json = nlohmann::json;
void Check(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
// Exercise the polling loop through the real local store. The injected claim
// failure has the same boundary as a failed Controller HTTP request.
class InterruptedBackend final : public HostdBackend {
public:
  InterruptedBackend(std::string path, std::atomic<bool> &interrupt,
                     std::atomic<bool> &injected)
      : local_(std::move(path)), interrupt_(interrupt), injected_(injected) {}
  std::optional<naim::HostAssignment>
  ClaimNextHostAssignment(const std::string &node, bool control_only,
                          bool release_allowed, bool download_allowed) override {
    if (interrupt_.exchange(false)) {
      injected_ = true;
      throw std::runtime_error("The Controller connection was interrupted.");
    }
    return local_.ClaimNextHostAssignment(node, control_only, release_allowed,
                                          download_allowed);
  }
  std::optional<naim::HostAssignment>
  ClaimRuntimeRequest(const std::string &node,
                      const std::string &busy_plane) override {
    if (interrupt_.exchange(false)) {
      injected_ = true;
      throw std::runtime_error("The Controller connection was interrupted.");
    }
    return local_.ClaimRuntimeRequest(node, busy_plane);
  }
  bool TransitionClaimedHostAssignment(int id, naim::HostAssignmentStatus state,
                                       const std::string &message) override {
    return local_.TransitionClaimedHostAssignment(id, state, message);
  }
  bool UpdateHostAssignmentProgress(int id, const Json &progress) override {
    return local_.UpdateHostAssignmentProgress(id, progress);
  }
  bool MayContinueTrainingPublication(int id, bool saving) override {
    return local_.MayContinueTrainingPublication(id, saving);
  }
  bool MayContinueModelDownload(int id) override {
    return local_.MayContinueModelDownload(id);
  }
  Json RequestModelArtifactChunk(const std::string &, const std::string &,
                                 const std::string &, std::uintmax_t,
                                 std::uintmax_t) override {
    throw std::runtime_error("Unexpected artifact chunk request.");
  }
  Json LoadModelArtifactChunk(const std::string &, int) override {
    throw std::runtime_error("Unexpected artifact chunk read.");
  }
  Json RequestModelArtifactManifest(const std::string &, const std::string &,
                                    const std::vector<std::string> &) override {
    throw std::runtime_error("Unexpected artifact manifest request.");
  }
  Json LoadModelArtifactManifest(const std::string &, int) override {
    throw std::runtime_error("Unexpected artifact manifest read.");
  }
  Json RequestFileTransferTicket(const std::string &, const std::string &,
                                 const std::vector<std::string> &) override {
    throw std::runtime_error("Unexpected transfer request.");
  }
  Json ValidateFileTransferTicket(const std::string &,
                                  const std::string &) override {
    throw std::runtime_error("Unexpected transfer check.");
  }
  Json RequestFileUploadTicket(const std::string &, const std::string &,
                               const std::string &, const std::string &,
                               std::uintmax_t, bool) override {
    throw std::runtime_error("Unexpected upload request.");
  }
  Json ValidateFileUploadTicket(const std::string &,
                                const std::string &) override {
    throw std::runtime_error("Unexpected upload check.");
  }
  void UpsertHostObservation(const naim::HostObservation &value) override {
    local_.UpsertHostObservation(value);
  }
  void UpsertHostTelemetry(const naim::HostTelemetryFrame &value) override {
    local_.UpsertHostTelemetry(value);
  }
  void AppendEvent(const naim::EventRecord &value) override {
    local_.AppendEvent(value);
  }
  void UpsertDiskRuntimeState(const naim::DiskRuntimeState &value) override {
    local_.UpsertDiskRuntimeState(value);
  }
  std::optional<naim::DiskRuntimeState>
  LoadDiskRuntimeState(const std::string &disk,
                       const std::string &node) override {
    return local_.LoadDiskRuntimeState(disk, node);
  }

private:
  LocalDbHostdBackend local_;
  std::atomic<bool> &interrupt_;
  std::atomic<bool> &injected_;
};
class LocalFactory final : public IHostdBackendFactory {
public:
  explicit LocalFactory(std::string path) : path_(std::move(path)) {}
  mutable std::atomic<bool> interrupt_claim{false};
  mutable std::atomic<bool> claim_interrupted{false};
  std::unique_ptr<HostdBackend> CreateBackend(
      const std::optional<std::string> &, const std::optional<std::string> &,
      const std::optional<std::string> &, const std::optional<std::string> &,
      const std::optional<std::string> &, const std::optional<std::string> &,
      const std::string &, const std::string &) const override {
    return std::make_unique<InterruptedBackend>(path_, interrupt_claim,
                                                claim_interrupted);
  }

private:
  std::string path_;
};
class Support final : public IHostdAssignmentSupport,
                      public IHostdObservationSupport {
public:
  mutable std::mutex mutex;
  mutable std::condition_variable changed;
  std::string database;
  mutable int control_id = 0;
  mutable int failed_control_id = 0;
  mutable bool failure_recorded = false;
  mutable bool second_started = false;
  mutable bool control_seen = false;
  mutable bool control_before_release = false;
  bool maintenance_case = false;
  std::string training_output;
  mutable int releases_started = 0;
  std::atomic<bool> *interrupt_claim = nullptr;
  mutable int training_assignment = 0;
  mutable bool reconciled_after_launch = false;
  mutable std::vector<std::string> requests;
  mutable bool update_active = false;
  mutable bool overlap = false;
  mutable bool lease_renewed = false;
  bool download_case = false;
  mutable int active_downloads = 0;
  mutable int max_downloads = 0;
  mutable int downloads_done = 0;
  naim::DesiredState
  RebaseStateForRuntimeRoot(naim::DesiredState, const std::string &,
                            const std::optional<std::string> &) const override {
    throw std::runtime_error(
        "Unexpected support operation: RebaseStateForRuntimeRoot");
  }
  nlohmann::json
  BuildAssignmentProgressPayload(const std::string &, const std::string &,
                                 const std::string &, int, const std::string &,
                                 const std::string &) const override {
    return Json::object();
  }
  void PublishAssignmentProgress(HostdBackend *, const std::optional<int> &,
                                 const nlohmann::json &) const override {}
  std::vector<std::string> ParseTaggedCsv(const std::string &,
                                          const std::string &) const override {
    throw std::runtime_error("Unexpected support operation: ParseTaggedCsv");
  }
  naim::HostObservation BuildObservedStateSnapshot(
      const std::string &node_name, const std::string &, const std::string &,
      naim::HostObservationStatus status, const std::string &,
      const std::optional<int> &) const override {
    naim::HostObservation observation;
    observation.node_name = node_name;
    observation.status = status;
    return observation;
  }
  HostdServiceProcessSnapshot
  CaptureServiceHostPids(const std::vector<std::string> &, const std::string &,
                        const std::string &, const std::string &) const override {
    throw std::runtime_error(
        "Unexpected support operation: CaptureServiceHostPids");
  }
  bool
  VerifyEvictionAssignment(const naim::DesiredState &, const std::string &,
                           const std::string &, const std::string &,
                           const HostdServiceProcessSnapshot &) const override {
    throw std::runtime_error(
        "Unexpected support operation: VerifyEvictionAssignment");
  }
  void ApplyDesiredNodeState(const naim::DesiredState &, const std::string &,
                             const std::string &,
                             const std::optional<std::string> &,
                             const std::string &, ComposeMode,
                             const std::string &, const std::optional<int> &,
                             const std::optional<int> &,
                             HostdBackend *) const override {
    throw std::runtime_error(
        "Unexpected support operation: ApplyDesiredNodeState");
  }
  void AdoptDesiredNodeState(const naim::DesiredState &, const std::string &,
                             const std::optional<std::string> &,
                             const std::string &,
                             const std::optional<int> &) const override {
    throw std::runtime_error(
        "Unexpected support operation: AdoptDesiredNodeState");
  }
  // The first download waits until other work of this worker is done.
  bool
  DownloadModelLibraryArtifacts(const nlohmann::json &, const std::string &,
                                HostdBackend *,
                                const std::optional<int> &) const override {
    if (!download_case)
      throw std::runtime_error(
          "Unexpected support operation: DownloadModelLibraryArtifacts");
    std::unique_lock lock(mutex);
    max_downloads = std::max(max_downloads, ++active_downloads);
    const bool other_work_done =
        changed.wait_for(lock, std::chrono::seconds(25),
                         [&] { return !requests.empty(); });
    --active_downloads;
    ++downloads_done;
    if (!other_work_done)
      throw std::runtime_error("A model download blocked other work.");
    return true;
  }
  void ReconcileModelTrainingJobs(const std::string &,
                                  HostdBackend *backend) const override {
    const std::lock_guard lock(mutex);
    if (maintenance_case && training_assignment > 0 &&
        !reconciled_after_launch) {
      reconciled_after_launch = backend->TransitionClaimedHostAssignment(
          training_assignment, naim::HostAssignmentStatus::Applied,
          "The fixture file operation finished.");
      changed.notify_all();
    }
  }
  nlohmann::json
  ControlModelTrainingJob(const nlohmann::json &payload) const override {
    if (payload.value("fail", false))
      throw std::runtime_error("The first control action failed.");
    const std::lock_guard lock(mutex);
    control_seen = true;
    changed.notify_all();
    return {{"state", "absent"}};
  }
  nlohmann::json ReleaseModelTrainingFiles(const nlohmann::json &payload,
                                           const std::string &, HostdBackend *,
                                           int) const override {
    std::unique_lock lock(mutex);
    if (maintenance_case) {
      if (++releases_started == 2) {
        naim::ControllerStore store(database);
        store.Initialize();
        naim::HostAssignment work;
        work.node_name = "fixture";
        work.plane_name = "fixture:ordinary";
        work.assignment_type = "model-training-run";
        work.desired_generation = 1;
        work.desired_state_json = Json{
            {"job_id", "ordinary-file-operation"},
            {"output_root", training_output},
            {"training_config",
             Json::object()}}.dump();
        store.EnsureHostAssignment(work);
        work.plane_name = "fixture:control";
        work.assignment_type = "model-training-control";
        work.desired_state_json = Json{{"action", "reconcile"}}.dump();
        control_id = store.EnsureHostAssignment(work);
      }
      if (!changed.wait_for(lock, std::chrono::seconds(25), [&] {
            return reconciled_after_launch && control_seen;
          }))
        throw std::runtime_error(
            "Maintenance blocked model launch, completion or control.");
      return {{"state", "released"}};
    }
    if (payload.at("case") == "failed") {
      if (!changed.wait_for(lock, std::chrono::seconds(5),
                            [&] { return second_started; }))
        throw std::runtime_error("The concurrent assignment did not start.");
      throw std::runtime_error("The first release failed.");
    }
    second_started = true;
    if (interrupt_claim)
      *interrupt_claim = true;
    changed.notify_all();
    if (!changed.wait_for(lock, std::chrono::seconds(5),
                          [&] { return failure_recorded; }))
      throw std::runtime_error("The first failure was not recorded.");
    // Let the polling loop consume the ready failed future before new control
    // arrives. A five-second bound makes the old unwind-and-join fail safely.
    changed.wait_for(lock, std::chrono::milliseconds(200),
                     [] { return false; });
    naim::ControllerStore store(database);
    store.Initialize();
    naim::HostAssignment control;
    control.node_name = "fixture";
    control.plane_name = "fixture:3";
    control.assignment_type = "model-training-control";
    control.desired_generation = 3;
    control.max_attempts = 1;
    control.desired_state_json = Json{{"action", "reconcile"}}.dump();
    control.desired_state_json =
        Json{{"action", "reconcile"}, {"fail", true}}.dump();
    failed_control_id = store.EnsureHostAssignment(control);
    control.plane_name = "fixture:4";
    control.desired_generation = 4;
    control.desired_state_json = Json{{"action", "reconcile"}}.dump();
    control_id = store.EnsureHostAssignment(control);
    control_before_release = changed.wait_for(lock, std::chrono::seconds(5),
                                              [&] { return control_seen; });
    return {{"state", "released"}};
  }
  void
  RunModelTrainingJob(const nlohmann::json &, const std::string &,
                      HostdBackend *,
                      const std::optional<int> &assignment) const override {
    if (maintenance_case && assignment) {
      const std::lock_guard lock(mutex);
      training_assignment = *assignment;
      changed.notify_all();
      return;
    }
    throw std::runtime_error(
        "Unexpected support operation: RunModelTrainingJob");
  }
  void ReadModelArtifactChunk(const nlohmann::json &, const std::string &,
                              HostdBackend *,
                              const std::optional<int> &) const override {
    throw std::runtime_error(
        "Unexpected support operation: ReadModelArtifactChunk");
  }
  void BuildModelArtifactManifest(const nlohmann::json &, const std::string &,
                                  HostdBackend *,
                                  const std::optional<int> &) const override {
    throw std::runtime_error(
        "Unexpected support operation: BuildModelArtifactManifest");
  }
  // The update waits until the requests of other planes are complete.
  void ApplyKnowledgeVaultService(const nlohmann::json &payload,
                                  const std::string &, const std::string &,
                                  HostdBackend *,
                                  const std::optional<int> &) const override {
    std::unique_lock lock(mutex);
    if (!payload.contains("wait_for")) {
      requests.push_back("second update");
      changed.notify_all();
      return;
    }
    update_active = true;
    const bool done = changed.wait_for(lock, std::chrono::seconds(30), [&] {
      return requests.size() >= payload.at("wait_for").get<std::size_t>();
    });
    update_active = false;
    if (!done)
      throw std::runtime_error("An update blocked the requests of others.");
  }
  void InspectKnowledgeVaultService(const nlohmann::json &, const std::string &,
                                    const std::string &, HostdBackend *,
                                    const std::optional<int> &) const override {
    throw std::runtime_error(
        "Unexpected support operation: InspectKnowledgeVaultService");
  }
  void StopKnowledgeVaultService(const nlohmann::json &, const std::string &,
                                 HostdBackend *,
                                 const std::optional<int> &) const override {
    throw std::runtime_error(
        "Unexpected support operation: StopKnowledgeVaultService");
  }
  void ExecuteRuntimeHttpProxy(const nlohmann::json &payload,
                               const std::string &, const std::string &,
                               HostdBackend *,
                               const std::optional<int> &id) const override {
    const auto name = payload.at("name").get<std::string>();
    if (name == "slow") {
      // A slow request ends only after a later request of the same worker.
      std::unique_lock lock(mutex);
      if (!changed.wait_for(lock, std::chrono::seconds(10), [&] {
            return std::find(requests.begin(), requests.end(), "fast") !=
                   requests.end();
          }))
        throw std::runtime_error("A slow request stopped the next requests.");
    }
    if (name == "long") {
      // Make the claim old. The lease renewal must change its time.
      const auto execute = [&](const char *sql) {
        sqlite3 *raw = nullptr;
        sqlite3_stmt *statement = nullptr;
        Check(sqlite3_open(database.c_str(), &raw) == SQLITE_OK &&
                  sqlite3_busy_timeout(raw, 5000) == SQLITE_OK &&
                  sqlite3_prepare_v2(raw, sql, -1, &statement, nullptr) ==
                      SQLITE_OK &&
                  sqlite3_bind_int(statement, 1, *id) == SQLITE_OK,
              "The lease check could not open the database.");
        const bool row = sqlite3_step(statement) == SQLITE_ROW;
        sqlite3_finalize(statement);
        sqlite3_close(raw);
        return row;
      };
      execute("UPDATE host_assignments SET updated_at=datetime('now','-40 "
              "seconds') WHERE id=?1");
      for (int attempt = 0; attempt < 75 && !lease_renewed; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        lease_renewed =
            execute("SELECT 1 FROM host_assignments WHERE id=?1 AND "
                    "updated_at>datetime('now','-20 seconds')");
      }
    }
    const std::lock_guard lock(mutex);
    overlap |= update_active && name == "own";
    requests.push_back(name);
    changed.notify_all();
    if (name == "failed")
      throw std::runtime_error("The runtime request failed.");
  }
  void ExecuteHostSelfUpdate(const nlohmann::json &, const std::string &,
                             const std::optional<std::string> &,
                             const std::optional<std::string> &,
                             const std::string &, HostdBackend *,
                             const std::optional<int> &) const override {
    throw std::runtime_error(
        "Unexpected support operation: ExecuteHostSelfUpdate");
  }
  void ShowDemoOps(const std::string &, const std::string &,
                   const std::optional<std::string> &) const override {
    throw std::runtime_error("Unexpected support operation: ShowDemoOps");
  }
  void ShowStateOps(const std::string &, const std::string &,
                    const std::string &, const std::string &,
                    const std::optional<std::string> &,
                    const std::string &) const override {
    throw std::runtime_error("Unexpected support operation: ShowStateOps");
  }
  nlohmann::json
  TrimManagedDisks(const std::optional<std::string> &) const override {
    throw std::runtime_error("Unexpected support operation: TrimManagedDisks");
  }
  void AppendHostdEvent(HostdBackend &, const std::string &category,
                        const std::string &event_type, const std::string &,
                        const Json &, const std::string &, const std::string &,
                        const std::string &, const std::optional<int> &,
                        const std::optional<int> &,
                        const std::string &) const override {
    if (category == "host-assignment" && event_type == "failed") {
      const std::lock_guard lock(mutex);
      failure_recorded = true;
      changed.notify_all();
    }
  }
  void ShowLocalState(const std::string &, const std::string &) const override {
  }
  void ShowRuntimeStatus(const std::string &,
                         const std::string &) const override {}
  naim::HostTelemetryFrame BuildTelemetryFrame(const std::string &,
                                               const std::string &,
                                               const std::string &, int, int,
                                               bool) const override {
    return {};
  }
};
} // namespace

int hostd_assignment_service_tests() {
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-assignment-failure-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto database = (root / "controller.sqlite").string();
  naim::ControllerStore store(database);
  store.Initialize();
  const auto add = [&](const std::string &type, const Json &payload,
                       int generation) {
    naim::HostAssignment assignment;
    assignment.node_name = "fixture";
    assignment.plane_name = "fixture:" + std::to_string(generation);
    assignment.assignment_type = type;
    assignment.desired_generation = generation;
    assignment.max_attempts = 1;
    assignment.desired_state_json = payload.dump();
    return store.EnsureHostAssignment(assignment);
  };
  const auto failed =
      add("model-training-workspace-release", {{"case", "failed"}}, 1);
  const auto second =
      add("model-training-workspace-release", {{"case", "waiting"}}, 2);
  LocalFactory factory(database);
  Support support;
  support.database = database;
  support.interrupt_claim = &factory.interrupt_claim;
  HostdObservationService observations(factory, support);
  const NodeAgentSettings settings;
  HostdAssignmentService service(factory, support, observations, settings);
  bool failure_returned = false;
  try {
    service.ApplyNextAssignment(database, std::nullopt, std::nullopt,
                                std::nullopt, std::nullopt, std::nullopt,
                                std::nullopt, "fixture", root.string(),
                                std::nullopt, root.string(), ComposeMode::Skip);
  } catch (const std::runtime_error &) {
    failure_returned = true;
  }
  Check(failure_returned, "The worker hid an asynchronous assignment failure.");
  Check(factory.claim_interrupted,
        "The fixture did not interrupt polling while a long task was active.");
  Check(support.second_started && support.control_before_release,
        "A failed async assignment blocked control until another long task "
        "ended.");
  const auto assignments = store.LoadHostAssignments("fixture");
  const auto status = [&](int id) {
    for (const auto &assignment : assignments)
      if (assignment.id == id)
        return assignment.status;
    throw std::runtime_error("A test assignment disappeared.");
  };
  Check(status(failed) == naim::HostAssignmentStatus::Failed &&
            status(second) == naim::HostAssignmentStatus::Applied &&
            status(support.failed_control_id) ==
                naim::HostAssignmentStatus::Failed &&
            status(support.control_id) == naim::HostAssignmentStatus::Applied,
        "Failure isolation lost an assignment result or replayed failed work.");
  const auto fair_database = (root / "fair.sqlite").string();
  naim::ControllerStore fair_store(fair_database);
  fair_store.Initialize();
  std::vector<int> releases;
  for (int index = 0; index < 2; ++index) {
    naim::HostAssignment release;
    release.node_name = "fixture";
    release.plane_name = "fixture:maintenance:" + std::to_string(index);
    release.assignment_type = "model-training-workspace-release";
    release.desired_generation = 1;
    release.desired_state_json = Json{{"case", "bounded maintenance"}}.dump();
    releases.push_back(fair_store.EnsureHostAssignment(release));
  }
  LocalFactory fair_factory(fair_database);
  Support fair_support;
  fair_support.database = fair_database;
  fair_support.maintenance_case = true;
  fair_support.training_output = (root / "storage/ordinary").string();
  std::filesystem::create_directories(root / "storage");
  std::filesystem::create_directories(root / "private");
  HostdObservationService fair_observations(fair_factory, fair_support);
  HostdAssignmentService fair_service(fair_factory, fair_support,
                                      fair_observations, settings);
  fair_service.ApplyNextAssignment(
      fair_database, std::nullopt, std::nullopt, std::nullopt, std::nullopt,
      std::nullopt, std::nullopt, "fixture", (root / "storage").string(),
      std::nullopt, (root / "private").string(), ComposeMode::Skip);
  Check(fair_support.releases_started == 2 &&
            fair_support.training_assignment > 0 &&
            fair_support.reconciled_after_launch && fair_support.control_seen,
        "Two long releases starved launch, completion or control.");
  for (int id : releases)
    Check(fair_store.LoadHostAssignment(id)->status ==
              naim::HostAssignmentStatus::Applied,
          "A concurrent maintenance result was lost.");
  // Requests of other planes do not wait for an update. A connection error or
  // a failed request does not stop this.
  const auto update_database = (root / "update.sqlite").string();
  naim::ControllerStore update_store(update_database);
  update_store.Initialize();
  const auto add_update = [&](const std::string &plane, const std::string &type,
                              const Json &payload) {
    naim::HostAssignment assignment;
    assignment.node_name = "fixture";
    assignment.plane_name = plane;
    assignment.assignment_type = type;
    assignment.max_attempts = 1;
    assignment.desired_state_json = payload.dump();
    return update_store.EnsureHostAssignment(assignment);
  };
  const auto request = [&](const std::string &target, const std::string &name) {
    return add_update("runtime-http-proxy:" + target + ":" + name,
                      "runtime-http-proxy", {{"name", name}});
  };
  const int update =
      add_update("knowledge-vault:kv", "knowledge-vault-apply",
                 {{"wait_for", 3}});
  LocalFactory update_factory(update_database);
  Support update_support;
  update_support.database = update_database;
  HostdObservationService update_observations(update_factory, update_support);
  HostdAssignmentService update_service(update_factory, update_support,
                                        update_observations, settings);
  std::vector<int> request_ids;
  std::thread sender([&] {
    {
      std::unique_lock lock(update_support.mutex);
      while (!update_support.update_active) {
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        lock.lock();
      }
    }
    update_factory.interrupt_claim = true;
    request_ids = {request("knowledge-vault:kv", "own"),
                   request("skills:plane", "failed"),
                   request("skills:plane", "long"),
                   request("skill-runner:other", "next")};
  });
  bool update_finished = false;
  try {
    update_service.ApplyNextAssignment(
        update_database, std::nullopt, std::nullopt, std::nullopt, std::nullopt,
        std::nullopt, std::nullopt, "fixture", root.string(), std::nullopt,
        root.string(), ComposeMode::Skip);
    update_finished = true;
  } catch (const std::runtime_error &) {
  }
  sender.join();
  Check(update_finished, "A request error stopped the update worker.");
  Check(update_factory.claim_interrupted,
        "The fixture did not interrupt a request claim during an update.");
  Check(update_store.LoadHostAssignment(update)->status ==
                naim::HostAssignmentStatus::Applied &&
            !update_support.overlap,
        "The update failed or used its service during the update.");
  Check(update_support.lease_renewed,
        "A long request lost its lease during an update.");
  const auto request_status = [&](std::size_t index) {
    return update_store.LoadHostAssignment(request_ids.at(index))->status;
  };
  Check(request_status(0) == naim::HostAssignmentStatus::Pending &&
            request_status(1) == naim::HostAssignmentStatus::Failed &&
            request_status(2) == naim::HostAssignmentStatus::Applied &&
            request_status(3) == naim::HostAssignmentStatus::Applied,
        "A request had an incorrect result during an update.");
  // After the update, the worker continues with the waiting request.
  update_service.ApplyNextAssignment(
      update_database, std::nullopt, std::nullopt, std::nullopt, std::nullopt,
      std::nullopt, std::nullopt, "fixture", root.string(), std::nullopt,
      root.string(), ComposeMode::Skip);
  Check(request_status(0) == naim::HostAssignmentStatus::Applied,
        "The request of the updated service was lost.");
  // A model download runs in its own slot. A plane update is not blocked by
  // it, and a second download waits for the first one.
  const auto download_database = (root / "download.sqlite").string();
  naim::ControllerStore download_store(download_database);
  download_store.Initialize();
  const auto add_download = [&](const std::string &plane,
                                const std::string &type) {
    naim::HostAssignment assignment;
    assignment.node_name = "fixture";
    assignment.plane_name = plane;
    assignment.assignment_type = type;
    assignment.max_attempts = 1;
    assignment.desired_state_json = Json{{"job_id", plane}}.dump();
    return download_store.EnsureHostAssignment(assignment);
  };
  const std::vector<int> download_ids = {
      add_download("model-library:first", "model-library-download"),
      add_download("model-library:second", "model-library-download"),
      add_download("knowledge-vault:kv", "knowledge-vault-apply")};
  LocalFactory download_factory(download_database);
  Support download_support;
  download_support.database = download_database;
  download_support.download_case = true;
  HostdObservationService download_observations(download_factory,
                                                 download_support);
  HostdAssignmentService download_service(download_factory, download_support,
                                          download_observations, settings);
  // The Hostd main loop calls the worker again while work is pending.
  for (int pass = 0; pass < 4 && download_support.downloads_done < 2; ++pass)
    download_service.ApplyNextAssignment(
        download_database, std::nullopt, std::nullopt, std::nullopt,
        std::nullopt, std::nullopt, std::nullopt, "fixture", root.string(),
        std::nullopt, root.string(), ComposeMode::Skip);
  Check(download_support.downloads_done == 2 &&
            download_support.max_downloads == 1,
        "Two model downloads ran at the same time.");
  for (const int id : download_ids)
    Check(download_store.LoadHostAssignment(id)->status ==
              naim::HostAssignmentStatus::Applied,
          "A model download blocked other work or lost its result.");
  // Runtime requests run in parallel slots: a slow request does not stop the
  // next requests, a request in a slot keeps its lease, and an update starts
  // only after the claimed requests end.
  const auto parallel_database = (root / "parallel.sqlite").string();
  naim::ControllerStore parallel_store(parallel_database);
  parallel_store.Initialize();
  const auto add_parallel = [&](const std::string &plane,
                                const std::string &type, const Json &payload) {
    naim::HostAssignment assignment;
    assignment.node_name = "fixture";
    assignment.plane_name = plane;
    assignment.assignment_type = type;
    assignment.max_attempts = 1;
    assignment.desired_state_json = payload.dump();
    return parallel_store.EnsureHostAssignment(assignment);
  };
  const std::vector<int> parallel_ids = {
      add_parallel("runtime-http-proxy:office:plane:slow", "runtime-http-proxy",
                   {{"name", "slow"}}),
      add_parallel("runtime-http-proxy:skill-runner:plane:long",
                   "runtime-http-proxy", {{"name", "long"}}),
      add_parallel("runtime-http-proxy:skill-runner:plane:fast",
                   "runtime-http-proxy", {{"name", "fast"}}),
      add_parallel("knowledge-vault:kv", "knowledge-vault-apply",
                   Json::object())};
  LocalFactory parallel_factory(parallel_database);
  Support parallel_support;
  parallel_support.database = parallel_database;
  HostdObservationService parallel_observations(parallel_factory,
                                                 parallel_support);
  HostdAssignmentService parallel_service(parallel_factory, parallel_support,
                                          parallel_observations, settings);
  parallel_service.ApplyNextAssignment(
      parallel_database, std::nullopt, std::nullopt, std::nullopt,
      std::nullopt, std::nullopt, std::nullopt, "fixture", root.string(),
      std::nullopt, root.string(), ComposeMode::Skip);
  for (const int id : parallel_ids)
    Check(parallel_store.LoadHostAssignment(id)->status ==
              naim::HostAssignmentStatus::Applied,
          "A runtime request or the update lost its result.");
  const auto &order = parallel_support.requests;
  const auto position = [&](const std::string &name) {
    return std::find(order.begin(), order.end(), name) - order.begin();
  };
  Check(order.size() == 4 && position("fast") < position("slow") &&
            position("slow") < position("second update") &&
            position("long") < position("second update"),
        "A slow request held the others, or the update overlapped them.");
  Check(parallel_support.lease_renewed,
        "A runtime request in a parallel slot lost its lease.");
  std::filesystem::remove_all(root);
  return 0;
}

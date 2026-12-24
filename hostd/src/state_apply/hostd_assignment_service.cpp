#include "naim/host/state_apply/hostd_assignment_service.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "naim/core/runtime_http_policy.h"
#include "naim/host/app/hostd_model_device_admission.h"
#include "naim/host/app/hostd_training_gpu_lease.h"
#include "naim/host/backend/local_db_hostd_backend.h"
#include "naim/host/state_apply/hostd_assignment_lock.h"
#include "naim/host/state_apply/hostd_model_library_delete.h"
#include "naim/host/state_apply/hostd_training_credentials.h"
#include "naim/host/state_apply/hostd_training_paths.h"
#include "naim/host/state_apply/hostd_training_storage.h"
#include "naim/host/state_apply/hostd_training_upload.h"
#include "naim/planning/compose_renderer.h"
#include "naim/planning/planner.h"
#include "naim/runtime/hugging_face_auth.h"
#include "naim/runtime/training_publication_control.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace naim::hostd {

namespace {

std::filesystem::path SelfUpdateMarkerPath(
    const std::string& state_root,
    const std::string& node_name) {
  return std::filesystem::path(state_root) / "control" /
         ("hostd-self-update-scheduled-" + node_name);
}

void WriteSelfUpdateMarker(
    const std::string& state_root,
    const std::string& node_name,
    int assignment_id) {
  const auto marker_path = SelfUpdateMarkerPath(state_root, node_name);
  std::filesystem::create_directories(marker_path.parent_path());
  std::ofstream out(marker_path, std::ios::binary | std::ios::trunc);
  if (out.is_open()) {
    out << assignment_id << "\n";
  }
}

template <typename Fn>
void RunBestEffort(const std::string& label, Fn&& fn) {
  try {
    fn();
  } catch (const std::exception& error) {
    std::cerr << "hostd warning: " << label << " failed: " << error.what() << "\n";
  }
}

naim::HostObservation BuildAssignmentObservation(
    const IHostdAssignmentSupport& support,
    const naim::HostAssignment& assignment,
    const std::string& node_name,
    const std::string& storage_root,
    const std::string& state_root,
    naim::HostObservationStatus status,
    const std::string& status_message) {
  auto observation = support.BuildObservedStateSnapshot(
      node_name,
      storage_root,
      state_root,
      status,
      status_message,
      assignment.id);
  if (!assignment.plane_name.empty()) {
    observation.plane_name = assignment.plane_name;
  }
  if (status == naim::HostObservationStatus::Applied) {
    observation.applied_generation = assignment.desired_generation;
  } else {
    observation.applied_generation = std::nullopt;
  }
  return observation;
}

}  // namespace

HostdAssignmentService::HostdAssignmentService(
    const IHostdBackendFactory& backend_factory,
    const IHostdAssignmentSupport& support,
    const HostdObservationService& observation_service,
    const NodeAgentSettings& settings)
    : backend_factory_(backend_factory),
      support_(support),
      observation_service_(observation_service),
      settings_(settings) {}

nlohmann::json HostdAssignmentService::TrimManagedDisks(
    const std::optional<std::string>& runtime_root) const {
  return support_.TrimManagedDisks(runtime_root);
}

void HostdAssignmentService::ShowStateOps(
    const std::string& db_path,
    const std::string& node_name,
    const std::string& artifacts_root,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root) const {
  support_.ShowStateOps(db_path, node_name, artifacts_root, storage_root, runtime_root, state_root);
}

std::string HostdAssignmentService::RenderStateCompose(
    const std::string &db_path, const std::string &node_name,
    const std::string &storage_root,
    const std::optional<std::string> &runtime_root) const {
  if (!std::filesystem::is_regular_file(db_path))
    throw std::runtime_error(
        "A compose preview needs an existing Controller database");
  naim::ControllerStore store(db_path);
  const auto state = store.LoadDesiredState();
  if (!state)
    throw std::runtime_error(
        "No desired state is available for compose preview");
  const auto rebased =
      support_.RebaseStateForRuntimeRoot(*state, storage_root, runtime_root);
  const auto desired = naim::SliceDesiredStateForNode(rebased, node_name);
  const auto plan = naim::FindNodeComposePlan(desired, node_name, settings_.compose);
  if (!plan)
    throw std::runtime_error("The requested node has no compose plan");
  return naim::RenderComposeYaml(HostdModelDeviceAdmission{}.Admit(*plan));
}

void HostdAssignmentService::ApplyStateOps(
    const std::string& db_path,
    const std::string& node_name,
    const std::string& artifacts_root,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    const ComposeMode compose_mode) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  LocalDbHostdBackend backend(db_path);
  const auto state = store.LoadDesiredState();
  if (!state.has_value()) {
    throw std::runtime_error("no desired state found in db '" + db_path + "'");
  }
  const auto desired_generation = store.LoadDesiredGeneration();

  const naim::DesiredState rebased_full_state =
      support_.RebaseStateForRuntimeRoot(*state, storage_root, runtime_root);
  const naim::DesiredState desired_node_state =
      naim::SliceDesiredStateForNode(rebased_full_state, node_name);

  std::cout << "db=" << db_path << "\n";
  try {
    support_.ApplyDesiredNodeState(
        desired_node_state,
        artifacts_root,
        storage_root,
        runtime_root,
        state_root,
        compose_mode,
        "hostd apply-state-ops",
        desired_generation,
        std::nullopt,
        &backend);
    observation_service_.ReportObservedState(
        backend,
        support_.BuildObservedStateSnapshot(
            node_name,
            storage_root,
            state_root,
            naim::HostObservationStatus::Applied,
            desired_generation.has_value()
                ? "applied desired generation " + std::to_string(*desired_generation)
                : "applied desired state"),
        "hostd observed-state-update");
  } catch (const std::exception& error) {
    observation_service_.ReportObservedState(
        backend,
        support_.BuildObservedStateSnapshot(
            node_name,
            storage_root,
            state_root,
            naim::HostObservationStatus::Failed,
            error.what()),
        "hostd observed-state-update");
    throw;
  }
}

void HostdAssignmentService::AdoptStateOps(
    const std::string& db_path,
    const std::string& node_name,
    const std::string& artifacts_root,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto state = store.LoadDesiredState();
  if (!state.has_value()) {
    throw std::runtime_error("no desired state found in db '" + db_path + "'");
  }
  const auto desired_generation = store.LoadDesiredGeneration();
  const naim::DesiredState rebased_full_state =
      support_.RebaseStateForRuntimeRoot(*state, storage_root, runtime_root);
  const naim::DesiredState desired_node_state =
      naim::SliceDesiredStateForNode(rebased_full_state, node_name);
  support_.AdoptDesiredNodeState(
      desired_node_state,
      artifacts_root,
      runtime_root,
      state_root,
      desired_generation);
}

void HostdAssignmentService::ApplyNextAssignment(
    const std::optional<std::string>& db_path,
    const std::optional<std::string>& controller_url,
    const std::optional<std::string>& host_private_key_path,
    const std::optional<std::string>& controller_fingerprint,
    const std::optional<std::string>& onboarding_key,
    const std::optional<std::string>& onboarding_key_file,
    const std::optional<std::string>& hostd_compose_file,
    const std::string& node_name,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    const ComposeMode compose_mode) const {
  const auto assignment_lock = HostdAssignmentLock::TryAcquire(state_root, node_name);
  if (!assignment_lock.has_value()) {
    std::cout << "assignment apply already in progress for node=" << node_name << "\n";
    return;
  }

  const auto create_backend = [&] {
    return backend_factory_.CreateBackend(
        db_path, controller_url, host_private_key_path, controller_fingerprint,
        onboarding_key, onboarding_key_file, node_name, storage_root);
  };
  auto backend = create_backend();
  auto publication_backend = create_backend();
  auto progress_backend = create_backend();
  std::atomic<int> active_assignment{0};
  std::atomic<int> active_request{0};
  // Maintenance has its own bounded slots. It must not fill model launch slots.
  constexpr auto task_count = 2 * TrainingLaunchLimit();
  std::array<std::atomic<int>, task_count> training_assignments{};
  // A model download has its own slot. It can take hours, so plane updates
  // and other work continue in this loop while it runs.
  std::atomic<int> download_assignment{0};
  std::array<std::atomic<int>, RuntimeProxyWorkerLimit()> proxy_assignments{};
  std::jthread lease_renewal([&](std::stop_token stop) {
    std::condition_variable_any wake;
    std::mutex mutex;
    std::unique_lock lock(mutex);
    while (!stop.stop_requested()) {
      wake.wait_for(lock, stop, std::chrono::seconds(10), [] { return false; });
      if (stop.stop_requested()) break;
      RunBestEffort("training lease renewal", [&] {
        for (const int id : {active_assignment.load(), active_request.load()})
          if (id > 0)
            progress_backend->UpdateHostAssignmentProgress(
                id, nlohmann::json{{"lease_only", true}});
        for (const auto &assignment : training_assignments)
          if (const int id = assignment.load(); id > 0)
            progress_backend->UpdateHostAssignmentProgress(
                id, nlohmann::json{{"lease_only", true}});
        if (const int id = download_assignment.load(); id > 0)
          progress_backend->UpdateHostAssignmentProgress(
              id, nlohmann::json{{"lease_only", true}});
        for (const auto &assignment : proxy_assignments)
          if (const int id = assignment.load(); id > 0)
            progress_backend->UpdateHostAssignmentProgress(
                id, nlohmann::json{{"lease_only", true}});
        support_.RenewModelTrainingJobLeases(node_name, progress_backend.get());
        support_.ObserveModelTrainingJobProgress(node_name,
                                                 progress_backend.get());
      });
    }
  });
  // Futures join before the lease thread is destroyed during stack unwinding.
  // Active publication must retain its claim even if a control request fails.
  std::array<std::future<void>, task_count> training_tasks;
  std::future<void> download_task;
  // Runtime proxy requests run in parallel slots. The client of a slot serves
  // one request at a time and stays for the next request of the slot. The
  // tasks join before their clients are destroyed.
  std::array<std::unique_ptr<HostdBackend>, RuntimeProxyWorkerLimit()>
      proxy_clients;
  std::array<std::future<void>, RuntimeProxyWorkerLimit()> proxy_tasks;
  bool assignment_failed = false;
  const auto collect_task = [&](std::future<void> &task) {
    try {
      task.get();
    } catch (const std::exception &error) {
      assignment_failed = true;
      std::cerr << "hostd warning: asynchronous assignment failed: "
                << error.what() << "\n";
    }
  };
  const auto downloading = [&] {
    return download_task.valid() &&
           download_task.wait_for(std::chrono::seconds(0)) !=
               std::future_status::ready;
  };
  // Collect the finished proxy requests and return a free slot, or the slot
  // count when all slots are busy.
  const auto free_proxy_slot = [&] {
    std::size_t free_slot = proxy_tasks.size();
    for (std::size_t index = 0; index < proxy_tasks.size(); ++index) {
      auto &task = proxy_tasks[index];
      if (task.valid() && task.wait_for(std::chrono::seconds(0)) ==
                              std::future_status::ready)
        collect_task(task);
      if (!task.valid() && free_slot == proxy_tasks.size())
        free_slot = index;
    }
    return free_slot;
  };
  const auto wait_for_proxy_requests = [&] {
    for (auto &task : proxy_tasks)
      if (task.valid())
        collect_task(task);
  };
  // Independent client sessions keep long polling and file publication from
  // blocking progress reports and lease renewal for this same worker.
  const auto reconcile = [&] {
    RunBestEffort("training GPU receipt delivery", [&] {
      RetryTrainingGpuReceipts(state_root, node_name, [&](const auto &receipt) {
        return publication_backend->ExchangeTrainingBudget(node_name, receipt);
      });
    });
    RunBestEffort("training reconciliation", [&] {
      support_.ReconcileModelTrainingJobs(node_name, publication_backend.get());
    });
  };
  auto reconciliation = std::async(std::launch::async, reconcile);
  const auto reconciling = [&] {
    return reconciliation.valid() &&
           reconciliation.wait_for(std::chrono::seconds(0)) !=
               std::future_status::ready;
  };
  const auto reconciliation_interval = std::chrono::seconds(10);
  auto next_reconciliation =
      std::chrono::steady_clock::now() + reconciliation_interval;
  const auto training_active = [&] {
    return std::any_of(training_tasks.begin(), training_tasks.end(),
                       [](auto &task) {
                         return task.valid() &&
                                task.wait_for(std::chrono::seconds(0)) !=
                                    std::future_status::ready;
                       });
  };
  std::size_t drain_count = 0;
  while (drain_count < RuntimeProxyDrainLimit() || training_active() ||
         reconciling() || downloading()) {
    if (training_active() && !reconciling() &&
        std::chrono::steady_clock::now() >= next_reconciliation) {
      if (reconciliation.valid())
        reconciliation.get();
      reconciliation = std::async(std::launch::async, reconcile);
      next_reconciliation =
          std::chrono::steady_clock::now() + reconciliation_interval;
    }
    std::size_t slot = task_count, release_slot = task_count;
    for (std::size_t index = 0; index < training_tasks.size(); ++index) {
      auto &task = training_tasks[index];
      if (task.valid() && task.wait_for(std::chrono::seconds(0)) ==
                              std::future_status::ready)
        // Each assignment records its own failure. Do not unwind this loop
        // and join other long tasks before serving stop or reconcile requests.
        collect_task(task);
      if (!task.valid()) {
        if (index < TrainingLaunchLimit() && slot == task_count)
          slot = index;
        if (index >= TrainingLaunchLimit() && release_slot == task_count)
          release_slot = index;
      }
    }
    if (download_task.valid() && !downloading())
      collect_task(download_task);
    const std::size_t proxy_slot = free_proxy_slot();
    if (proxy_slot == proxy_tasks.size()) {
      // Claim new work only when a request slot is free.
      for (auto &task : proxy_tasks)
        if (task.valid()) {
          task.wait_for(std::chrono::milliseconds(50));
          break;
        }
      continue;
    }
    std::optional<naim::HostAssignment> assignment;
    try {
      assignment = backend->ClaimNextHostAssignment(
          node_name, slot == task_count, release_slot != task_count,
          !download_task.valid());
    } catch (const std::exception &error) {
      if (!training_active() && !reconciling() && !downloading())
        throw;
      // Unwinding joins all active futures. Keep the control loop available
      // when a controller restart or connection failure interrupts a claim.
      std::cerr << "hostd warning: claiming next assignment failed: "
                << error.what() << "\n";
      std::this_thread::sleep_for(std::chrono::seconds(1));
      continue;
    }
    if (!assignment.has_value()) {
      if (drain_count == 0) {
        std::cout << "no pending assignments for node=" << node_name << "\n";
      }
      if (training_active()) {
        for (auto &task : training_tasks)
          if (task.valid() && task.wait_for(std::chrono::seconds(0)) !=
                                  std::future_status::ready) {
            task.wait_for(std::chrono::milliseconds(100));
            break;
          }
        continue;
      }
      if (downloading()) {
        download_task.wait_for(std::chrono::milliseconds(100));
        continue;
      }
      if (reconciliation.valid() &&
          reconciliation.wait_for(std::chrono::seconds(2)) !=
              std::future_status::ready)
        continue;
      break;
    }

    if (assignment->assignment_type == "model-training-run" ||
        assignment->assignment_type == "controller-check-inputs" ||
        assignment->assignment_type == "model-training-workspace-release" ||
        assignment->assignment_type == "model-training-artifact-cleanup" ||
        assignment->assignment_type == "model-training-cache-trim") {
      if (assignment->assignment_type == "model-training-workspace-release" ||
          assignment->assignment_type == "model-training-artifact-cleanup" ||
          assignment->assignment_type == "model-training-cache-trim")
        slot = release_slot;
      if (slot == task_count)
        throw std::runtime_error(
            "The controller returned work without an available worker slot.");
      auto training_backend = create_backend();
      training_assignments[slot].store(assignment->id);
      training_tasks[slot] = std::async(
          std::launch::async,
          [&, slot, claimed = *assignment,
           client = std::move(training_backend)]() mutable {
            try {
              ApplyClaimedAssignment(
                  client, claimed, db_path, controller_url,
                  host_private_key_path, hostd_compose_file, node_name,
                  storage_root, runtime_root, state_root, compose_mode);
            } catch (...) {
              training_assignments[slot].store(0);
              throw;
            }
            training_assignments[slot].store(0);
          });
      ++drain_count;
      continue;
    }
    if (assignment->assignment_type == "model-library-download") {
      download_assignment.store(assignment->id);
      download_task = std::async(
          std::launch::async,
          [&, claimed = *assignment, client = create_backend()]() mutable {
            try {
              ApplyClaimedAssignment(
                  client, claimed, db_path, controller_url,
                  host_private_key_path, hostd_compose_file, node_name,
                  storage_root, runtime_root, state_root, compose_mode);
            } catch (...) {
              download_assignment.store(0);
              throw;
            }
            download_assignment.store(0);
          });
      ++drain_count;
      continue;
    }
    if (assignment->assignment_type == "runtime-http-proxy") {
      auto &client = proxy_clients[proxy_slot];
      if (!client)
        client = create_backend();
      proxy_assignments[proxy_slot].store(assignment->id);
      proxy_tasks[proxy_slot] = std::async(
          std::launch::async,
          [&, proxy_slot, claimed = *assignment]() {
            try {
              ApplyClaimedAssignment(
                  proxy_clients[proxy_slot], claimed, db_path, controller_url,
                  host_private_key_path, hostd_compose_file, node_name,
                  storage_root, runtime_root, state_root, compose_mode);
            } catch (...) {
              proxy_assignments[proxy_slot].store(0);
              throw;
            }
            proxy_assignments[proxy_slot].store(0);
          });
      ++drain_count;
      continue;
    }
    active_assignment.store(assignment->id);
    // A request and an update of its plane never overlap: the claimed
    // requests end before this assignment starts.
    wait_for_proxy_requests();
    try {
      // Serve other planes during a long update. The thread stops before the
      // next assignment, so a request and an update of its plane never overlap.
      std::jthread requests;
      if (ServesRequestsDuringAssignment(*assignment) &&
          !assignment->plane_name.empty())
        requests = std::jthread([&, busy_plane = assignment->plane_name](
                                    std::stop_token stop) {
          std::unique_ptr<HostdBackend> client;
          while (!stop.stop_requested()) {
            std::optional<naim::HostAssignment> request;
            try {
              if (!client)
                client = create_backend();
              request = client->ClaimRuntimeRequest(node_name, busy_plane);
            } catch (const std::exception &error) {
              std::cerr << "hostd warning: claiming a runtime request failed: "
                        << error.what() << "\n";
              client.reset();
            }
            if (!request) {
              std::this_thread::sleep_for(std::chrono::milliseconds(250));
              continue;
            }
            active_request.store(request->id);
            // A failed request records its own result. Continue with others.
            RunBestEffort("runtime request", [&] {
              ApplyClaimedAssignment(
                  client, *request, db_path, controller_url,
                  host_private_key_path, hostd_compose_file, node_name,
                  storage_root, runtime_root, state_root, compose_mode);
            });
            active_request.store(0);
          }
        });
      ApplyClaimedAssignment(
          backend, *assignment, db_path, controller_url, host_private_key_path,
          hostd_compose_file, node_name, storage_root, runtime_root, state_root,
          compose_mode);
    } catch (const std::exception &error) {
      assignment_failed = true;
      std::cerr << "hostd warning: assignment failed: " << error.what() << "\n";
    }
    active_assignment.store(0);
    ++drain_count;
    if (!ShouldDrainAfterAssignment(*assignment) && !training_active() &&
        !reconciling() && !downloading()) {
      break;
    }
  }
  wait_for_proxy_requests();
  for (auto &task : training_tasks)
    if (task.valid())
      collect_task(task);
  if (download_task.valid())
    collect_task(download_task);
  reconciliation.get();
  if (assignment_failed)
    throw std::runtime_error(
        "An assignment failed. Its recorded result is retained.");
  if (drain_count > 1) {
    std::cout << "runtime_proxy_drain_count=" << drain_count << "\n";
  }
}

void HostdAssignmentService::ApplyClaimedAssignment(
    std::unique_ptr<HostdBackend>& backend,
    const naim::HostAssignment& claimed_assignment,
    const std::optional<std::string>& db_path,
    const std::optional<std::string>& controller_url,
    const std::optional<std::string>& host_private_key_path,
    const std::optional<std::string>& hostd_compose_file,
    const std::string& node_name,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    const ComposeMode compose_mode) const {
  const auto* assignment = &claimed_assignment;

  std::cout << "hostd apply-next-assignment\n";
  if (controller_url.has_value()) {
    std::cout << "controller=" << *controller_url << "\n";
  } else {
    std::cout << "db=" << db_path.value_or((std::filesystem::path("var") / "controller.sqlite").string())
              << "\n";
  }
  std::cout << "assignment_id=" << assignment->id << "\n";
  std::cout << "assignment_type=" << assignment->assignment_type << "\n";
  std::cout << "desired_generation=" << assignment->desired_generation << "\n";
  if (runtime_root.has_value()) {
    std::cout << "runtime_root=" << *runtime_root << "\n";
  }
  std::cout << "state_root=" << state_root << "\n";
  std::cout << "compose_mode=" << (compose_mode == ComposeMode::Exec ? "exec" : "skip") << "\n";

  const std::string assignment_context =
      assignment->status_message.empty() ? "" : " [" + assignment->status_message + "]";
  std::filesystem::path training_credential_file;

  try {
    if (assignment->assignment_type == "model-library-delete") {
      const auto payload = nlohmann::json::parse(assignment->desired_state_json);
      // The storage root comes from this node, not from the assignment.
      const auto receipt =
          DeleteModelLibraryPaths(payload.value("paths", nlohmann::json::array()), storage_root);
      if (!backend->UpdateHostAssignmentProgress(
              assignment->id, {{"model_library_delete", receipt}}) ||
          !backend->TransitionClaimedHostAssignment(
              assignment->id,
              naim::HostAssignmentStatus::Applied,
              "deleted " + std::to_string(receipt.at("deleted").size()) +
                  " model library paths; " +
                  std::to_string(receipt.at("missing").size()) + " were missing"))
        throw std::runtime_error("The model delete receipt was not accepted.");
      support_.AppendHostdEvent(
          *backend,
          "model-library",
          "deleted",
          "deleted model library files on node " + node_name,
          nlohmann::json{{"item_path", payload.value("item_path", std::string{})},
                         {"receipt", receipt}},
          assignment->plane_name,
          node_name,
          "",
          assignment->id,
          std::nullopt,
          "info");
      return;
    }
    if (assignment->assignment_type == "model-library-download") {
      const auto payload = nlohmann::json::parse(assignment->desired_state_json);
      if (payload.contains("sealed_hugging_face_token")) {
        if (!host_private_key_path.has_value()) {
          throw std::runtime_error("host private key is required for Hugging Face login");
        }
        std::ifstream key_file(*host_private_key_path);
        std::string private_key;
        key_file >> private_key;
        if (private_key.empty()) {
          throw std::runtime_error("host private key is unavailable");
        }
        const std::string token = naim::OpenSealedWithSigningPrivateKeyBase64(
            payload.at("sealed_hugging_face_token").get<std::string>(),
            private_key);
        naim::StoreHuggingFaceToken(settings_.hugging_face, token);
      }
      support_.PublishAssignmentProgress(
          backend.get(),
          assignment->id,
          support_.BuildAssignmentProgressPayload(
              "starting",
              "Starting model download",
              "Storage node accepted the model library download assignment.",
              5,
              assignment->plane_name,
              node_name));
      if (!support_.DownloadModelLibraryArtifacts(
              payload, node_name, backend.get(), assignment->id)) {
        // With the "http" transport, a resumed job continues from the partial file.
        support_.PublishAssignmentProgress(
            backend.get(),
            assignment->id,
            support_.BuildAssignmentProgressPayload(
                "stopped",
                "Model download stopped",
                "The operator stopped the model library download.",
                100,
                assignment->plane_name,
                node_name));
        backend->TransitionClaimedHostAssignment(
            assignment->id, naim::HostAssignmentStatus::Failed,
            "model library download stopped by operator");
        support_.AppendHostdEvent(
            *backend, "model-library", "stopped",
            "stopped model library download on node " + node_name,
            nlohmann::json{{"assignment_type", assignment->assignment_type}},
            assignment->plane_name, node_name, "", assignment->id, std::nullopt,
            "info");
        return;
      }
      support_.PublishAssignmentProgress(
          backend.get(),
          assignment->id,
          support_.BuildAssignmentProgressPayload(
              "completed",
              "Model download completed",
              "Storage node finished the model library download assignment.",
              100,
              assignment->plane_name,
              node_name));
      backend->TransitionClaimedHostAssignment(
          assignment->id,
          naim::HostAssignmentStatus::Applied,
          "downloaded model library artifacts on attempt " +
              std::to_string(assignment->attempt_count) + "/" +
              std::to_string(assignment->max_attempts));
      support_.AppendHostdEvent(
          *backend,
          "model-library",
          "downloaded",
          "downloaded model library artifacts on node " + node_name,
          nlohmann::json{
              {"assignment_type", assignment->assignment_type},
              {"attempt_count", assignment->attempt_count},
              {"max_attempts", assignment->max_attempts},
          },
          assignment->plane_name,
          node_name,
          "",
          assignment->id,
          std::nullopt,
          "info");
      return;
    }
    if (assignment->assignment_type == "training-storage-upload") {
      const auto payload = nlohmann::json::parse(assignment->desired_state_json);
      const auto received = ReceiveTrainingUpload(
          storage_root, payload.at("upload_id"), assignment->id,
          [&](const nlohmann::json& input) { return backend->ExchangeTrainingUpload(node_name, input); },
          [&](const nlohmann::json& progress) {
            backend->UpdateHostAssignmentProgress(assignment->id, {{"report", progress}});
          });
      backend->UpdateHostAssignmentProgress(assignment->id, {{"report", received}});
      backend->TransitionClaimedHostAssignment(
          assignment->id, naim::HostAssignmentStatus::Applied,
          "Training upload " + received.at("state").get<std::string>());
      return;
    }
    if (assignment->assignment_type == "training-storage-list") {
      const auto listing = ListTrainingStorage(
          storage_root, nlohmann::json::parse(assignment->desired_state_json));
      backend->UpdateHostAssignmentProgress(
          assignment->id, {{"report", {{"listing", listing}}}});
      backend->TransitionClaimedHostAssignment(
          assignment->id, naim::HostAssignmentStatus::Applied,
          "storage directory listed");
      return;
    }
    if (assignment->assignment_type == "model-training-inspect") {
      auto inspection = nlohmann::json::parse(assignment->desired_state_json);
      inspection["job_id"] = "inspection-" + std::to_string(assignment->id);
      inspection["output_root"] = (std::filesystem::path(storage_root) / "training-inspections" / std::to_string(assignment->id)).string();
      if (inspection.value("base_model_path", std::string{}).empty()) {
        inspection["base_model_path"] = std::filesystem::path(inspection.at("dataset_source").get<std::string>()).parent_path().string();
      }
      inspection["training_config"]["dry_run"] = true;
      inspection["training_config"]["inspection_only"] = true;
      inspection.erase("training_credentials_file");
      inspection["_training_path_context"] = {
          {"storage_root", storage_root},
          {"state_root", state_root},
          {"private_key_path", host_private_key_path.value_or("")}};
      TrainingPaths(inspection.at("_training_path_context"))
          .ValidateOutput(inspection.at("output_root").get<std::string>());
      support_.RunModelTrainingJob(inspection, node_name, backend.get(), assignment->id);
      return;
    }
    if (assignment->assignment_type == "controller-check-inputs") {
      auto payload = nlohmann::json::parse(assignment->desired_state_json);
      payload["_training_path_context"] = {
          {"storage_root", storage_root}, {"state_root", state_root},
          {"private_key_path", host_private_key_path.value_or("")}};
      const auto receipt = support_.PrepareControllerCheckInputs(
          payload, node_name, backend.get(), assignment->id);
      if (!backend->UpdateHostAssignmentProgress(assignment->id, {{"controller_inputs", receipt}}) ||
          !backend->TransitionClaimedHostAssignment(assignment->id,
              naim::HostAssignmentStatus::Applied, "Controller check inputs copied and verified"))
        throw std::runtime_error("The checked input copy receipt was refused.");
      return;
    }
    if (assignment->assignment_type == "model-training-workspace-release" ||
        assignment->assignment_type == "model-training-artifact-cleanup" ||
        assignment->assignment_type == "model-training-cache-trim") {
      auto payload = nlohmann::json::parse(assignment->desired_state_json);
      payload["_training_path_context"] = {
          {"storage_root", storage_root},
          {"state_root", state_root},
          {"private_key_path", host_private_key_path.value_or("")}};
      const auto receipt = support_.ReleaseModelTrainingFiles(
          payload, node_name, backend.get(), assignment->id);
      if (!backend->UpdateHostAssignmentProgress(
              assignment->id,
              {{assignment->assignment_type == "model-training-artifact-cleanup"
                    ? "artifact_cleanup"
                : assignment->assignment_type == "model-training-cache-trim"
                    ? "cache_trim"
                    : "workspace_release",
                receipt}}) ||
          !backend->TransitionClaimedHostAssignment(
              assignment->id, naim::HostAssignmentStatus::Applied,
              assignment->assignment_type == "model-training-cache-trim"
                  ? "Unused Training input cache released"
                  : "Completed workspace released; records retained on "
                    "storage"))
        throw std::runtime_error(
            "The workspace release receipt was not accepted.");
      return;
    }
    if (assignment->assignment_type == "model-training-control") {
      auto control = nlohmann::json::parse(assignment->desired_state_json);
      // Other actions can save this payload in a file that containers read.
      if (control.value("action", std::string{}) == "inspect_workspace")
        control["_training_path_context"] = {
            {"storage_root", storage_root},
            {"state_root", state_root},
            {"private_key_path", host_private_key_path.value_or("")}};
      const auto control_result = support_.ControlModelTrainingJob(control);
      if(!control_result.empty())backend->UpdateHostAssignmentProgress(assignment->id,nlohmann::json{{"probe",control_result}});
      backend->TransitionClaimedHostAssignment(
          assignment->id, naim::HostAssignmentStatus::Applied,
          "training control delivered");
      return;
    }
    if (assignment->assignment_type == "model-training-run") {
      const bool publication_only =
          naim::HasTrainingPublicationProgress(*assignment);
      if (!publication_only)
        support_.PublishAssignmentProgress(
            backend.get(),
            assignment->id,
            support_.BuildAssignmentProgressPayload(
                "starting",
                "Starting model training",
                "Training node accepted the model training assignment.",
                5,
                assignment->plane_name,
                node_name));
      auto training_payload = nlohmann::json::parse(assignment->desired_state_json);
      training_payload.erase("training_credentials_file");
      training_payload["publication_only"] = publication_only;
      training_payload["_training_path_context"] = {
          {"storage_root", storage_root},
          {"state_root", state_root},
          {"private_key_path", host_private_key_path.value_or("")}};
      TrainingPaths(training_payload.at("_training_path_context"))
          .ValidateOutput(
              training_payload.at("output_root").get<std::string>());
      auto &training_config = training_payload["training_config"];
      if (training_config.contains("executor_credential_envelope")) {
        const auto envelope = training_config.at("executor_credential_envelope")
                                  .get<std::string>();
        training_config.erase("executor_credential_envelope");
        const auto completed =
            std::filesystem::path(
                training_payload.at("output_root").get<std::string>()) /
            "reports" /
            ("assignment-" + std::to_string(assignment->id) + ".json");
        if (!publication_only && !std::filesystem::is_regular_file(completed)) {
          if (!host_private_key_path)
            throw std::runtime_error(
                "The node signing key is required for Training credentials.");
          training_credential_file = WriteTrainingCredentialFile(
              envelope, *host_private_key_path, state_root, assignment->id);
          training_payload["training_credentials_file"] =
              training_credential_file.string();
        }
      }
      training_payload["publication_attempt"] = assignment->attempt_count;
      training_payload["publication_max_attempts"] = assignment->max_attempts;
      support_.RunModelTrainingJob(
          training_payload,
          node_name,
          backend.get(),
          assignment->id);
      // The supervisor reports the terminal state after the detached container
      // exits.
      return;
    }
    if (assignment->assignment_type == "model-artifact-read-chunk") {
      support_.ReadModelArtifactChunk(
          nlohmann::json::parse(assignment->desired_state_json),
          node_name,
          backend.get(),
          assignment->id);
      backend->TransitionClaimedHostAssignment(
          assignment->id,
          naim::HostAssignmentStatus::Applied,
          "read model artifact chunk on attempt " +
              std::to_string(assignment->attempt_count) + "/" +
              std::to_string(assignment->max_attempts));
      return;
    }
    if (assignment->assignment_type == "model-artifact-build-manifest") {
      support_.BuildModelArtifactManifest(
          nlohmann::json::parse(assignment->desired_state_json),
          node_name,
          backend.get(),
          assignment->id);
      backend->TransitionClaimedHostAssignment(
          assignment->id,
          naim::HostAssignmentStatus::Applied,
          "built model artifact manifest on attempt " +
              std::to_string(assignment->attempt_count) + "/" +
              std::to_string(assignment->max_attempts));
      return;
    }
    if (assignment->assignment_type == "knowledge-vault-apply") {
      support_.ApplyKnowledgeVaultService(
          nlohmann::json::parse(assignment->desired_state_json),
          node_name,
          storage_root,
          backend.get(),
          assignment->id);
      backend->TransitionClaimedHostAssignment(
          assignment->id,
          naim::HostAssignmentStatus::Applied,
          "applied knowledge vault service on attempt " +
              std::to_string(assignment->attempt_count) + "/" +
              std::to_string(assignment->max_attempts));
      return;
    }
    if (assignment->assignment_type == "knowledge-vault-inspect") {
      support_.InspectKnowledgeVaultService(
          nlohmann::json::parse(assignment->desired_state_json),
          node_name,
          storage_root,
          backend.get(),
          assignment->id);
      backend->TransitionClaimedHostAssignment(
          assignment->id,
          naim::HostAssignmentStatus::Applied,
          "inspected knowledge vault candidate");
      return;
    }
    if (assignment->assignment_type == "knowledge-vault-stop") {
      support_.StopKnowledgeVaultService(
          nlohmann::json::parse(assignment->desired_state_json),
          node_name,
          backend.get(),
          assignment->id);
      backend->TransitionClaimedHostAssignment(
          assignment->id,
          naim::HostAssignmentStatus::Applied,
          "stopped knowledge vault service on attempt " +
              std::to_string(assignment->attempt_count) + "/" +
              std::to_string(assignment->max_attempts));
      return;
    }
    if (assignment->assignment_type == "runtime-http-proxy") {
      support_.ExecuteRuntimeHttpProxy(
          nlohmann::json::parse(assignment->desired_state_json),
          node_name,
          state_root,
          backend.get(),
          assignment->id);
      backend->TransitionClaimedHostAssignment(
          assignment->id,
          naim::HostAssignmentStatus::Applied,
          "proxied runtime HTTP request on attempt " +
              std::to_string(assignment->attempt_count) + "/" +
              std::to_string(assignment->max_attempts));
      return;
    }
    if (assignment->assignment_type == "hostd-self-update") {
      support_.ExecuteHostSelfUpdate(
          nlohmann::json::parse(assignment->desired_state_json),
          node_name,
          host_private_key_path,
          hostd_compose_file,
          state_root,
          backend.get(),
          assignment->id);
      backend->TransitionClaimedHostAssignment(
          assignment->id,
          naim::HostAssignmentStatus::Applied,
          "scheduled hostd self-update on attempt " +
              std::to_string(assignment->attempt_count) + "/" +
              std::to_string(assignment->max_attempts));
      support_.AppendHostdEvent(
          *backend,
          "host-assignment",
          "hostd-self-update-scheduled",
          "scheduled hostd self-update on node " + node_name,
          nlohmann::json{
              {"assignment_type", assignment->assignment_type},
              {"attempt_count", assignment->attempt_count},
              {"max_attempts", assignment->max_attempts},
          },
          assignment->plane_name,
          node_name,
          "",
          assignment->id,
          std::nullopt,
          "info");
      WriteSelfUpdateMarker(state_root, node_name, assignment->id);
      return;
    }

    if (assignment->assignment_type != "apply-node-state" &&
        assignment->assignment_type != "drain-node-state" &&
        assignment->assignment_type != "stop-plane-state" &&
        assignment->assignment_type != "delete-plane-state" &&
        assignment->assignment_type != "evict-workers") {
      throw std::runtime_error("unsupported assignment type '" + assignment->assignment_type + "'");
    }

    const naim::DesiredState rebased_state = support_.RebaseStateForRuntimeRoot(
        naim::DeserializeDesiredStateJson(assignment->desired_state_json),
        storage_root,
        runtime_root);
    const bool is_drain_assignment = assignment->assignment_type == "drain-node-state";
    const bool is_stop_assignment = assignment->assignment_type == "stop-plane-state";
    const bool is_delete_assignment = assignment->assignment_type == "delete-plane-state";
    const bool is_eviction_assignment = assignment->assignment_type == "evict-workers";
    const auto victim_names =
        is_eviction_assignment
            ? support_.ParseTaggedCsv(assignment->status_message, "victims")
            : std::vector<std::string>{};
    const auto victim_host_pids =
        is_eviction_assignment ? support_.CaptureServiceHostPids(
            victim_names, state_root, node_name, rebased_state.plane_name)
                               : HostdServiceProcessSnapshot{};
    const std::string applying_status_message =
        (is_drain_assignment ? "draining node for desired generation "
                             : (is_stop_assignment
                                    ? "stopping plane state for desired generation "
                             : (is_delete_assignment
                                    ? "deleting plane state for desired generation "
                             : (is_eviction_assignment
                                    ? "evicting rollout workers for desired "
                                    "generation "
                                  : "applying desired generation ")))) +
        std::to_string(assignment->desired_generation) + assignment_context;
    const std::string apply_trace_label =
        is_drain_assignment
            ? "hostd drain-assignment-ops"
            : (is_stop_assignment
                   ? "hostd stop-plane-assignment-ops"
                   : (is_delete_assignment
                          ? "hostd delete-plane-assignment-ops"
                          : (is_eviction_assignment
                                 ? "hostd eviction-assignment-ops"
                                 : "hostd apply-assignment-ops")));

    RunBestEffort("report applying observed state", [&]() {
      observation_service_.ReportObservedState(
          *backend,
          BuildAssignmentObservation(
              support_,
              *assignment,
              node_name,
              storage_root,
              state_root,
              naim::HostObservationStatus::Applying,
              applying_status_message),
          "hostd observed-state-update");
    });

    support_.ApplyDesiredNodeState(
        rebased_state,
        assignment->artifacts_root,
        storage_root,
        runtime_root,
        state_root,
        compose_mode,
        apply_trace_label,
        assignment->desired_generation,
        assignment->id,
        backend.get());

    if (is_eviction_assignment &&
        compose_mode == ComposeMode::Exec &&
        !support_.VerifyEvictionAssignment(
            rebased_state,
            node_name,
            state_root,
            assignment->status_message,
            victim_host_pids)) {
      throw std::runtime_error("eviction verification timed out; gpu resources were not released");
    }

    RunBestEffort("report applied observed state", [&]() {
      observation_service_.ReportObservedState(
          *backend,
          BuildAssignmentObservation(
              support_,
              *assignment,
              node_name,
              storage_root,
              state_root,
              naim::HostObservationStatus::Applied,
              (is_drain_assignment ? "drained node for desired generation "
                                   : (is_stop_assignment
                                          ? "stopped plane state for desired generation "
                                   : (is_eviction_assignment
                                          ? "evicted rollout workers for desired "
                                   "generation "
                                 : "applied desired generation "))) +
                  std::to_string(assignment->desired_generation) + assignment_context),
          "hostd observed-state-update");
    });

    backend->TransitionClaimedHostAssignment(
        assignment->id,
        naim::HostAssignmentStatus::Applied,
        (is_drain_assignment ? "drained node for desired generation "
                             : (is_stop_assignment
                                    ? "stopped plane state for desired generation "
                             : (is_eviction_assignment
                                    ? "evicted rollout workers for desired generation "
                                    : "applied desired generation "))) +
            std::to_string(assignment->desired_generation) +
            assignment_context +
            " on attempt " + std::to_string(assignment->attempt_count) + "/" +
            std::to_string(assignment->max_attempts));
    RunBestEffort("append applied hostd event", [&]() {
      support_.AppendHostdEvent(
          *backend,
          "host-assignment",
          "applied",
          "applied assignment on node " + node_name,
          nlohmann::json{
              {"assignment_type", assignment->assignment_type},
              {"desired_generation", assignment->desired_generation},
              {"attempt_count", assignment->attempt_count},
              {"max_attempts", assignment->max_attempts},
          },
          assignment->plane_name,
          node_name,
          "",
          assignment->id,
          std::nullopt,
          "info");
    });
  } catch (const std::exception& error) {
    if (!training_credential_file.empty()) {
      std::error_code ignored;
      std::filesystem::remove(training_credential_file, ignored);
    }
    const std::string error_message = error.what();
    RunBestEffort("publish failed assignment progress", [&]() {
      support_.PublishAssignmentProgress(
          backend.get(),
          assignment->id,
          support_.BuildAssignmentProgressPayload(
              "failed",
              "Assignment failed",
              error_message,
              100,
              assignment->plane_name,
              node_name));
    });
    if (ShouldReportFailedObservation(*assignment)) {
      RunBestEffort("report failed observed state", [&]() {
        observation_service_.ReportObservedState(
            *backend,
            BuildAssignmentObservation(
                support_,
                *assignment,
                node_name,
                storage_root,
                state_root,
                naim::HostObservationStatus::Failed,
                error_message),
            "hostd observed-state-update");
      });
    }
    if (ShouldRetryFailedAssignment(*assignment)) {
      backend->TransitionClaimedHostAssignment(
          assignment->id,
          naim::HostAssignmentStatus::Pending,
          "attempt " + std::to_string(assignment->attempt_count) + "/" +
              std::to_string(assignment->max_attempts) + " failed: " +
              error_message + assignment_context);
    } else {
      backend->TransitionClaimedHostAssignment(
          assignment->id,
          naim::HostAssignmentStatus::Failed,
          "attempt " + std::to_string(assignment->attempt_count) + "/" +
              std::to_string(assignment->max_attempts) + " exhausted: " +
              error_message + assignment_context);
    }
    RunBestEffort("append failed hostd event", [&]() {
      support_.AppendHostdEvent(
          *backend, FailureEventCategory(*assignment), "failed",
          FailureEventMessage(*assignment, error_message),
          nlohmann::json{
              {"assignment_type", assignment->assignment_type},
              {"desired_generation", assignment->desired_generation},
              {"attempt_count", assignment->attempt_count},
              {"max_attempts", assignment->max_attempts},
          },
          assignment->plane_name, node_name, "", assignment->id, std::nullopt,
          FailureEventSeverity(*assignment, error_message));
    });
    throw;
  }
}

}  // namespace naim::hostd

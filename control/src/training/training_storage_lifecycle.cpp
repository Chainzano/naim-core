#include "naim/control/training/training_storage_lifecycle.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/security/crypto_utils.h"
#include "naim/control/training/training_artifacts.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <map>
#include <set>
#include <stdexcept>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
constexpr std::uint64_t GiB = 1024ULL * 1024 * 1024;
constexpr int ConnectionRetryLimit = 2;
constexpr std::int64_t ConnectionRetrySeconds = 10 * 60;
constexpr auto UnverifiedReason =
    "Keep unfinished work or work without checked recovery state.";
constexpr auto ConsumerReason = "A graph consumer has not finished.";
std::string Setting(const std::string &id) {
  return "training.storage.plan." + id;
}
std::set<std::string> Jobs(const Json &run) {
  std::set<std::string> jobs;
  for (const auto &stage : run.at("stages"))
    if (!stage.value("reused", false))
      for (const auto &job : stage.at("job_ids"))
        jobs.insert(job.get<std::string>());
  return jobs;
}
bool Done(const Json &stage) {
  const auto status = stage.value(
      "manual_status", stage.value("status", std::string("pending")));
  return status == "completed" || status == "skipped" ||
         stage.value("branch_skipped", false);
}
bool HasFutureConsumer(const Json &run, const std::string &job,
                       bool owns_inputs) {
  if (run.value("workflow_finished", false) ||
      run.value("control", std::string{}) != "running")
    return false;
  for (const auto &source : run.at("stages")) {
    if (std::find(source.at("job_ids").begin(), source.at("job_ids").end(),
                  Json(job)) == source.at("job_ids").end())
      continue;
    std::set<std::string> pending{source.at("key").get<std::string>()}, seen;
    while (!pending.empty()) {
      const auto key = *pending.begin();
      pending.erase(pending.begin());
      if (!seen.insert(key).second)
        continue;
      for (const auto &edge : run.at("graph").at("edges")) {
        if (edge.at("source") != key ||
            (!owns_inputs &&
             edge.value("targetHandle", std::string{}) == "after"))
          continue;
        for (const auto &consumer : run.at("stages"))
          if (consumer.at("key") == edge.at("target") && !Done(consumer))
            return true;
        // A preparation report gates model work that uses its owned input
        // copies. Keep those copies through later dependent checks as well.
        if (owns_inputs)
          pending.insert(edge.at("target").get<std::string>());
      }
    }
  }
  return false;
}
Json Read(ControllerStore &store, const std::string &id) {
  const auto value = store.LoadControllerSetting(Setting(id));
  if (!value)
    throw std::out_of_range("Storage cleanup plan not found.");
  return Json::parse(*value);
}
void Save(ControllerStore &store, const Json &plan) {
  store.UpsertControllerSetting(Setting(plan.at("id")), plan.dump());
}
void Owned(const Json &plan, const std::string &run, int owner,
           const std::string &key) {
  if (plan.at("run_id") != run || plan.at("owner_user_id") != owner ||
      plan.at("mcp_key_id") != key)
    throw std::out_of_range("Storage cleanup plan not found for this owner.");
}
std::string RetentionReason(ControllerStore &store, const Json &source,
                            const std::string &job) {
  const auto work = store.LoadModelTrainingJob(job);
  if (!work)
    return "The recorded Training job is unavailable.";
  const auto config = Json::parse(work->training_config_json);
  if (HasFutureConsumer(source, job,
                        config.value("executor_owned_inputs", false)))
    return ConsumerReason;
  // Legacy graph settings can contain literal paths. Keep these pins; checked
  // artifact edges are resolved again from canonical storage at dispatch.
  for (const auto &record : store.LoadPendingTrainingStoragePins()) {
    if (record.id == source.at("id").get<std::string>())
      continue;
    const auto run = Json::parse(record.payload_json);
    if (run.value("control", std::string{}) != "running")
      continue;
    const auto graph = run.value("graph", Json::object()).dump();
    if (!work->output_root.empty() &&
        graph.find(work->output_root) != std::string::npos)
      return "Another unfinished graph pins this workspace path.";
  }
  return {};
}
bool MayClean(ControllerStore &store, const Json &run, const std::string &id) {
  if (id.empty())
    return true;
  const auto key = McpKeys(store.db_path()).Read(id);
  const auto mode = key.value("model_delete", std::string("none"));
  return McpKeys::Allows(key, "training", true) && mode != "none" &&
         (mode == "all" || run.value("mcp_key_id", std::string{}) == id);
}
std::int64_t UnixNow() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
bool ConnectionFailure(std::string message) {
  // Earlier attempts follow the last error in brackets. Use the last error.
  const std::string exhausted = "exhausted: ";
  if (const auto start = message.find(exhausted); start != std::string::npos)
    message = message.substr(start + exhausted.size());
  message = message.substr(0, message.find(" ["));
  return message.find("failed to connect to ") != std::string::npos;
}
std::string ExactReason(TrainingArtifacts &artifacts, const Json &run,
                        const std::string &job, const std::string &reason) {
  if (reason == UnverifiedReason)
    return artifacts.WorkspaceRetentionReason(job);
  const bool open_failure =
      run.value("control", std::string{}) == "running" &&
      !run.value("workflow_finished", false) &&
      std::any_of(run.at("stages").begin(), run.at("stages").end(),
                  [](const Json &stage) {
                    return stage.value("manual_status", std::string{}) ==
                           "failed";
                  });
  if (reason == ConsumerReason && open_failure)
    return "A waiting graph action can use these files. This run has a failed "
           "action, but it is not closed. After you close the run, automatic "
           "cleanup can release its completed workspaces.";
  return reason;
}
Json StopPlan(ControllerStore &store, Json plan, const std::string &message) {
  for (const auto &item : plan.at("items")) {
    if (!item.contains("release") ||
        item.value("state", std::string{}) == "released")
      continue;
    for (const auto &assignment : store.LoadHostAssignments(
             item.at("release").at("node_name").get<std::string>(),
             std::nullopt,
             "training-storage-release:" +
                 item.at("job_id").get<std::string>()))
      if (assignment.status != HostAssignmentStatus::Applied &&
          assignment.status != HostAssignmentStatus::Failed)
        store.UpdateHostAssignmentStatus(assignment.id,
                                         HostAssignmentStatus::Failed, message);
  }
  plan["state"] = "stopped";
  plan["message"] = message;
  Save(store, plan);
  return plan;
}
Json PumpPlan(ControllerStore &store, Json plan, const std::string &lease,
              const std::function<void()> &renew) {
  if (plan.at("state") == "completed" || plan.at("state") == "preview")
    return plan;
  const auto key = plan.at("mcp_key_id").get<std::string>();
  if (!key.empty() &&
      !McpKeys(store.db_path()).CanTrainRun(plan.at("run_id"))) {
    return StopPlan(store, plan,
                    "Training management access is no longer available.");
  }
  const auto source = store.LoadModelTrainingRun(plan.at("run_id"));
  if (!source)
    throw std::runtime_error("The cleanup source run is unavailable.");
  const auto run = Json::parse(source->payload_json);
  if (!MayClean(store, run, key))
    return StopPlan(store, plan,
                    "Local cleanup permission is no longer available.");
  if (plan.value("automatic", false) &&
      plan.value("source_was_running", false) &&
      run.value("control", std::string{}) != "running")
    return StopPlan(store, plan,
                    "The source run was stopped. Retain its cleanup plan.");
  if (plan.at("state") != "queued" && plan.at("state") != "running")
    return plan;
  TrainingArtifacts artifacts(store);
  bool waiting = false;
  std::size_t dispatched = 0;
  for (auto &item : plan["items"]) {
    if (renew)
      renew();
    if (item.value("state", std::string{}) == "released" ||
        item.value("state", std::string{}) == "retained")
      continue;
    const auto job = item.at("job_id").get<std::string>();
    try {
      if (!item.contains("release")) {
        if (dispatched >= 2) {
          waiting = true;
          continue;
        }
        ++dispatched;
        const auto reason = RetentionReason(store, run, job);
        if (!reason.empty()) {
          item["state"] = "retained";
          item["reason"] = reason;
          continue;
        }
        const auto approved = item.value("operator_release", Json());
        if (artifacts.PreviewWorkspaceRelease(job, approved)
                .at("release_key") != item.at("release_key")) {
          item["state"] = "retained";
          item["reason"] = "The release inputs changed. Create a new preview.";
          continue;
        }
        item["release"] = artifacts.RetireWorkspace(job, lease, approved);
        item["state"] = "running";
        Save(store, plan); // Record the intended deletion before dispatch.
      }
      const auto &release = item.at("release");
      const auto plane = "training-storage-release:" + job;
      std::optional<HostAssignment> latest;
      for (const auto &assignment : store.LoadHostAssignments(
               release.at("node_name").get<std::string>(), std::nullopt, plane))
        if (assignment.assignment_type == "model-training-workspace-release" &&
            (!latest || latest->id < assignment.id))
          latest = assignment;
      const bool retry =
          latest &&
          (latest->status == HostAssignmentStatus::Failed ||
           latest->status == HostAssignmentStatus::Superseded) &&
          latest->desired_generation <
              item.value("dispatch_generation", plan.value("attempt", 0) + 1);
      if (latest && !retry) {
        if (Json::parse(latest->desired_state_json).at("plan") != release)
          throw std::runtime_error(
              "The existing storage release belongs to a different plan.");
        if (latest->status == HostAssignmentStatus::Applied) {
          const auto receipt =
              Json::parse(latest->progress_json).at("workspace_release");
          artifacts.ConfirmWorkspaceRelease(job, receipt, latest->id);
          item["receipt"] = receipt;
          item["state"] = "released";
        } else if (latest->status == HostAssignmentStatus::Failed &&
                   plan.value("explicit_request", false) &&
                   item.value("connection_retries", 0) < ConnectionRetryLimit &&
                   ConnectionFailure(latest->status_message)) {
          waiting = true;
          if (!item.contains("retry_at")) {
            item["retry_at"] = UnixNow() + ConnectionRetrySeconds;
          } else if (item.at("retry_at").get<std::int64_t>() <= UnixNow()) {
            item["connection_retries"] =
                item.value("connection_retries", 0) + 1;
            item["dispatch_generation"] = latest->desired_generation + 1;
            item.erase("retry_at");
          }
        } else if (latest->status == HostAssignmentStatus::Failed ||
                   latest->status == HostAssignmentStatus::Superseded) {
          item["state"] = "retained";
          item["reason"] = latest->status_message;
          item["retryable"] = true;
        } else
          waiting = true;
      } else {
        HostAssignment assignment;
        assignment.node_name = release.at("node_name");
        assignment.plane_name = plane;
        assignment.assignment_type = "model-training-workspace-release";
        assignment.desired_generation =
            item.value("dispatch_generation", plan.value("attempt", 0) + 1);
        assignment.desired_state_json =
            Json{{"plan", release}, {"owner_run_id", plan.at("run_id")}}.dump();
        store.EnsureHostAssignment(assignment);
        waiting = true;
      }
    } catch (const std::invalid_argument &error) {
      item["state"] = "retained";
      item["reason"] = error.what();
    }
  }
  const bool failed = std::any_of(
      plan.at("items").begin(), plan.at("items").end(), [](const Json &item) {
        return item.value("state", std::string{}) == "retained" &&
               item.value("retryable", false);
      });
  plan["state"] = waiting ? "running" : failed ? "failed" : "completed";
  Save(store, plan);
  return plan;
}
} // namespace

std::uint64_t TrainingStorageReservation(const Json &config,
                                         std::set<std::string> &present) {
  auto bytes = config.value("min_free_disk_bytes", std::uint64_t{0});
  if (!config.contains("storage_missing_inputs"))
    return bytes + config.value("storage_input_bytes", std::uint64_t{0});
  for (const auto &[sha, size] : config.at("storage_missing_inputs").items())
    if (present.insert(sha).second)
      bytes += size.get<std::uint64_t>();
  return bytes;
}
void QueueTrainingCacheTrim(ControllerStore &store, const std::string &node,
                            std::uint64_t target, const Json &keep_versions,
                            const Json &cache) {
  // Workspace links pin all cached files. Another trim cannot free space.
  const bool measured = cache.is_object() && cache.value("complete", false) &&
                        cache.contains("reclaimable_bytes");
  if (measured && cache.at("reclaimable_bytes") == 0)
    return;
  const auto host = store.LoadRegisteredHost(node);
  if (!host ||
      Json::parse(host->capabilities_json)
              .value("runtime_capabilities", Json::object())
              .value("training_input_cache", 0) < 2 ||
      TrainingStoragePolicy(store, node).at("automatic_cleanup") != true)
    return;
  const auto mode = std::getenv("NAIM_TRAINING_STORAGE_AUTOMATION");
  if (mode && std::string(mode) == "preview")
    return;
  Json plan = {{"cache_trim", true},
               {"node_name", node},
               {"target_free_bytes", target},
               {"keep_versions", keep_versions}};
  if (measured)
    plan["reclaimable_bytes"] = cache.at("reclaimable_bytes");
  plan["trim_key"] = naim::ComputeSha256Hex(plan.dump());
  std::optional<HostAssignment> latest;
  const auto plane = "training-cache-trim:" + node;
  for (const auto &assignment :
       store.LoadHostAssignments(node, std::nullopt, plane))
    if (!latest || assignment.id > latest->id)
      latest = assignment;
  if (latest) {
    if (latest->status == HostAssignmentStatus::Pending ||
        latest->status == HostAssignmentStatus::Claimed ||
        latest->status == HostAssignmentStatus::Held)
      return;
    if (const auto stamp =
            store.LoadControllerSetting("training.storage.trim-last." + node)) {
      const auto age = ControllerTimeSupport::HeartbeatAgeSeconds(*stamp);
      // Wait longer when the same request removed no files. A change of the
      // target, the kept versions or the reclaimable bytes is a new request.
      const auto progress = Json::parse(latest->progress_json, nullptr, false);
      const auto receipt = progress.is_object()
                               ? progress.value("cache_trim", Json::object())
                               : Json::object();
      const bool no_effect =
          latest->status == HostAssignmentStatus::Applied &&
          receipt.value("trim_key", Json()) == plan.at("trim_key") &&
          receipt.value("removed_files", Json()) == 0;
      if (age && *age >= 0 && *age < (no_effect ? 15 * 60 : 30))
        return;
    }
  }
  HostAssignment assignment;
  assignment.node_name = node;
  assignment.plane_name = plane;
  assignment.assignment_type = "model-training-cache-trim";
  assignment.desired_generation = latest ? latest->desired_generation + 1 : 1;
  assignment.desired_state_json = Json{{"plan", plan}}.dump();
  store.EnsureHostAssignment(assignment);
  store.UpsertControllerSetting("training.storage.trim-last." + node,
                                ControllerTimeSupport::UtcNowSqlTimestamp());
}
void ValidateTrainingStoragePolicy(const Json &policy) {
  if (!policy.is_object() || policy.size() > 3)
    throw std::invalid_argument("Use a Training storage policy object.");
  for (const auto &[key, value] : policy.items()) {
    if (key == "automatic_cleanup" && value.is_boolean())
      continue;
    if ((key == "reserve_gib" || key == "reserve_percent") &&
        value.is_number() && std::isfinite(value.get<double>()) && value >= 0 &&
        value <= (key == "reserve_percent" ? 50 : 1048576))
      continue;
    throw std::invalid_argument("Use automatic_cleanup, reserve_gib or "
                                "reserve_percent within their allowed range.");
  }
}
Json TrainingStoragePolicy(ControllerStore &store, const std::string &node) {
  Json policy = {{"automatic_cleanup", true},
                 {"reserve_gib", 32},
                 {"reserve_percent", 10}};
  if (const auto value =
          store.LoadControllerSetting("training.storage.policy." + node))
    policy.update(Json::parse(*value));
  return policy;
}
Json TrainingStorageNodes(ControllerStore &store) {
  Json nodes = Json::array();
  for (const auto &host : store.LoadRegisteredHosts()) {
    const auto capabilities = Json::parse(host.capabilities_json);
    const auto root = capabilities.value("storage_root", std::string{});
    if (root.empty())
      continue;
    const auto policy = TrainingStoragePolicy(store, host.node_name);
    Json node = {{"node_name", host.node_name},
                 {"policy", policy},
                 {"measurement_status", "unavailable"}};
    if (const auto observation = store.LoadHostObservation(host.node_name)) {
      const auto telemetry =
          Json::parse(observation->disk_telemetry_json, nullptr, false);
      const auto age =
          ControllerTimeSupport::HeartbeatAgeSeconds(observation->heartbeat_at);
      if (telemetry.is_object() && telemetry.contains("items"))
        for (const auto &disk : telemetry.at("items")) {
          if (disk.value("disk_name", std::string{}) != "storage-root" ||
              disk.value("mount_point", std::string{}) != root)
            continue;
          const auto free = disk.value("free_bytes", std::uint64_t{0});
          const auto total = disk.value("total_bytes", std::uint64_t{0});
          const auto reserve = std::max(
              static_cast<std::uint64_t>(
                  policy.at("reserve_gib").get<double>() * GiB),
              static_cast<std::uint64_t>(
                  total * policy.at("reserve_percent").get<double>() / 100));
          node.update(
              {{"measurement_status", age && *age <= 120 && *age >= -30 &&
                                              host.session_state == "connected"
                                          ? "current"
                                          : "stale"},
               {"free_bytes", free},
               {"total_bytes", total},
               {"reserve_bytes", reserve},
               {"pressure", free < reserve},
               {"cache", telemetry.value("training_cache", Json(nullptr))}});
        }
    }
    std::uint64_t reserved = 0;
    std::set<std::string> present;
    if (const auto observed = store.LoadHostObservation(host.node_name)) {
      const auto telemetry =
          Json::parse(observed->disk_telemetry_json, nullptr, false);
      if (telemetry.is_object())
        for (const auto &sha : telemetry.value("training_cache", Json::object())
                                   .value("available_versions", Json::array()))
          if (sha.is_string())
            present.insert(sha);
    }
    for (const auto &state : {"queued", "running", "stopping"})
      for (const auto &job : store.LoadModelTrainingJobs(state))
        if (job.node_name == host.node_name) {
          const auto config = Json::parse(job.training_config_json);
          reserved += TrainingStorageReservation(config, present);
        }
    node["reserved_bytes"] = reserved;
    if (node.contains("cache") && node["cache"].is_object())
      node["cache"].erase("available_versions");
    nodes.push_back(node);
  }
  return nodes;
}

Json TrainingStorageLifecycle::Preview(const Json &run, int owner,
                                       const std::string &key) {
  if (!MayClean(store_, run, key))
    throw std::invalid_argument(
        "This MCP key cannot release these Training working copies.");
  Json plan = {{"run_id", run.at("id")},    {"owner_user_id", owner},
               {"mcp_key_id", key},         {"items", Json::array()},
               {"retained", Json::array()}, {"state", "preview"}};
  TrainingArtifacts artifacts(store_);
  for (const auto &job : Jobs(run)) {
    if (renew_)
      renew_();
    if (artifacts.WorkspaceReleaseState(job) == "released")
      continue;
    std::string reason;
    if (!artifacts.CanRetireWorkspace(job))
      reason = UnverifiedReason;
    if (reason.empty())
      reason = RetentionReason(store_, run, job);
    if (reason.empty()) {
      try {
        const auto release = artifacts.PreviewWorkspaceRelease(job);
        plan["items"].push_back({{"job_id", job},
                                 {"release_key", release.at("release_key")},
                                 {"state", "pending"}});
        continue;
      } catch (const std::exception &error) {
        reason = error.what();
      }
    }
    plan["retained"].push_back({{"job_id", job}, {"reason", reason}});
  }
  plan["id"] = naim::ComputeSha256Hex(plan.dump());
  if (const auto previous =
          store_.LoadControllerSetting(Setting(plan.at("id"))))
    return Json::parse(*previous);
  Save(store_, plan);
  return plan;
}
Json TrainingStorageLifecycle::Execute(const std::string &run,
                                       const std::string &id, int owner,
                                       const std::string &key,
                                       bool explicit_request) {
  auto plan = Status(run, id, owner, key);
  const auto source = store_.LoadModelTrainingRun(run);
  if (!source || !MayClean(store_, Json::parse(source->payload_json), key))
    throw std::invalid_argument(
        "This MCP key cannot release these Training working copies.");
  if (const auto active =
          store_.LoadControllerSetting("training.storage.active." + run)) {
    const auto prior = Read(store_, *active);
    if (prior.at("id") != id &&
        (prior.at("state") == "queued" || prior.at("state") == "running"))
      throw std::invalid_argument(
          "Reconcile the existing local cleanup before starting another plan.");
  }
  if (plan.at("state") != "queued" && plan.at("state") != "running") {
    if (plan.at("state") != "preview")
      plan["attempt"] = plan.value("attempt", 0) + 1;
    for (auto &item : plan["items"])
      if (item.value("state", std::string{}) != "released") {
        const auto job = store_.LoadModelTrainingJob(item.at("job_id"));
        int generation = 1;
        if (job)
          for (const auto &assignment : store_.LoadHostAssignments(
                   job->node_name, std::nullopt,
                   "training-storage-release:" + job->id))
            if (assignment.assignment_type ==
                "model-training-workspace-release")
              generation = std::max(
                  generation,
                  assignment.desired_generation +
                      (assignment.status == HostAssignmentStatus::Failed ||
                       assignment.status == HostAssignmentStatus::Superseded));
        item["dispatch_generation"] = generation;
        item["state"] = "pending";
        for (const auto *field :
             {"reason", "retryable", "connection_retries", "retry_at"})
          item.erase(field);
      }
    plan["explicit_request"] = explicit_request;
    plan["state"] = "queued";
    plan.erase("message");
    Save(store_, plan);
  }
  store_.UpsertControllerSetting("training.storage.active." + run, id);
  return plan;
}
Json TrainingStorageLifecycle::Cancel(const std::string &run,
                                      const std::string &id, int owner,
                                      const std::string &key) {
  return StopPlan(store_, Status(run, id, owner, key),
                  "Local cleanup was stopped. Retain its plan for recovery.");
}
Json TrainingStorageLifecycle::Status(const std::string &run,
                                      const std::string &id, int owner,
                                      const std::string &key) {
  auto plan = Read(store_, id);
  Owned(plan, run, owner, key);
  return plan;
}
Json TrainingStorageLifecycle::OperatorChoice(const Json &run,
                                              const std::string &job) {
  if (!Jobs(run).contains(job))
    throw std::out_of_range("This run does not own the Training job.");
  TrainingArtifacts artifacts(store_);
  const auto kind = artifacts.OperatorReleaseKind(job);
  if (kind.empty() || !artifacts.WorkspaceReleaseState(job).empty())
    return nullptr;
  Json choice = {{"job_id", job}, {"kind", kind}};
  try {
    if (const auto reason = RetentionReason(store_, run, job); !reason.empty())
      throw std::invalid_argument(ExactReason(artifacts, run, job, reason));
    choice["source"] = artifacts.PreviewWorkspaceRelease(job, {{"kind", kind}});
  } catch (const std::invalid_argument &error) {
    choice["state"] = "blocked";
    choice["message"] = error.what();
    return choice;
  }
  const auto &source = choice.at("source");
  std::optional<HostAssignment> latest;
  for (const auto &assignment :
       store_.LoadHostAssignments(source.at("node_name").get<std::string>(),
                                  std::nullopt, "training-inspection:" + job))
    if (!latest || latest->id < assignment.id)
      latest = assignment;
  if (latest)
    choice["inspection_id"] = latest->id;
  const auto request =
      latest ? Json::parse(latest->desired_state_json) : Json::object();
  if (!latest || latest->status == HostAssignmentStatus::Superseded ||
      request.value("assignment_id", Json()) !=
          source.at("source_assignment_id") ||
      request.value("copies", Json()) != source.at("copies")) {
    choice["state"] = "inspection_required";
    return choice;
  }
  if (latest->status != HostAssignmentStatus::Applied) {
    choice["state"] = latest->status == HostAssignmentStatus::Failed
                          ? "inspection_failed"
                          : "inspecting";
    choice["message"] = latest->status_message;
    return choice;
  }
  const auto progress = Json::parse(latest->progress_json, nullptr, false);
  const auto probe =
      progress.is_object() ? progress.value("probe", Json()) : Json();
  if (!probe.is_object() || probe.value("job_id", Json()) != job ||
      probe.value("assignment_id", Json()) !=
          source.at("source_assignment_id") ||
      !probe.contains("inventory")) {
    choice["state"] = "inspection_failed";
    choice["message"] = "The worker returned an invalid inspection.";
    return choice;
  }
  const auto &inventory = probe.at("inventory");
  choice["inventory"] = inventory;
  if (kind == "not_started" && (inventory.at("started") != false ||
                                !inventory.at("unpublished").empty())) {
    choice["state"] = "blocked";
    choice["message"] = "The worker found files that can show a Training "
                        "start. Keep this workspace.";
    return choice;
  }
  choice["release_key"] =
      artifacts
          .PreviewWorkspaceRelease(job,
                                   {{"kind", kind}, {"inventory", inventory}})
          .at("release_key");
  choice["state"] = "approval_required";
  choice["effects"] = {
      "NAIM permanently removes each item in the unpublished list.",
      "NAIM first checks all published results on the storage node. This can "
      "read a large amount of data.",
      "After the release, automatic cleanup can remove cached input files "
      "that no other workspace uses."};
  return choice;
}
Json TrainingStorageLifecycle::Retention(const Json &run) {
  Json items = Json::array();
  TrainingArtifacts artifacts(store_);
  for (const auto &job : Jobs(run)) {
    const auto release = artifacts.WorkspaceReleaseStatus(job);
    const auto state = release.value("state", std::string{});
    if (state == "released")
      continue;
    Json item = {{"job_id", job}};
    if (!release.empty()) {
      item["release"] = release;
      item["reason"] = release.value("stuck", false)
                           ? "The last release failed. If no connection retry "
                             "is waiting, an operator must start it again. " +
                                 release.value("message", std::string{})
                           : "The workspace release is in progress.";
      items.push_back(item);
      continue;
    }
    std::string reason;
    if (!artifacts.CanRetireWorkspace(job))
      reason = UnverifiedReason;
    if (reason.empty())
      reason = RetentionReason(store_, run, job);
    if (reason.empty()) {
      try {
        artifacts.PreviewWorkspaceRelease(job);
        item["available"] = true;
      } catch (const std::exception &error) {
        reason = error.what();
      }
    }
    item["reason"] = ExactReason(artifacts, run, job, reason);
    if (const auto choice = OperatorChoice(run, job); !choice.is_null())
      item["operator_choice"] = choice;
    items.push_back(item);
  }
  return items;
}
Json TrainingStorageLifecycle::Describe(const Json &run, Json plan) {
  TrainingArtifacts artifacts(store_);
  for (auto &item : plan.at("retained"))
    item["reason"] =
        ExactReason(artifacts, run, item.at("job_id"), item.at("reason"));
  return plan;
}
Json TrainingStorageLifecycle::Inspect(const Json &run,
                                       const std::string &job) {
  const auto choice = OperatorChoice(run, job);
  if (choice.is_null() || !choice.contains("source"))
    throw std::invalid_argument(choice.is_null()
                                    ? "This work has no operator release."
                                    : choice.at("message").get<std::string>());
  if (choice.value("state", std::string{}) == "inspecting")
    return choice;
  const auto &source = choice.at("source");
  HostAssignment inspection;
  inspection.node_name = source.at("node_name");
  inspection.plane_name = "training-inspection:" + job;
  inspection.assignment_type = "model-training-control";
  inspection.desired_generation = 1;
  for (const auto &assignment : store_.LoadHostAssignments(
           inspection.node_name, std::nullopt, inspection.plane_name))
    inspection.desired_generation = std::max(inspection.desired_generation,
                                             assignment.desired_generation + 1);
  inspection.desired_state_json = Json{
      {"action", "inspect_workspace"},
      {"job_id", job},
      {"run_id", source.at("run_id")},
      {"node_name", source.at("node_name")},
      {"assignment_id", source.at("source_assignment_id")},
      {"output_root", source.at("output_root")},
      {"copies", source.at("copies")}}.dump();
  store_.EnsureHostAssignment(inspection);
  return OperatorChoice(run, job);
}
Json TrainingStorageLifecycle::ReleaseApproved(const Json &run,
                                               const Json &approval,
                                               int owner) {
  for (const auto *field : {"accept_file_removal", "accept_cache_removal"})
    if (approval.value(field, Json()) != true)
      throw std::invalid_argument(
          "Approve the permanent file removal and the possible cache removal.");
  const auto job = approval.at("job_id").get<std::string>();
  const auto choice = OperatorChoice(run, job);
  if (choice.is_null() ||
      choice.value("state", std::string{}) != "approval_required" ||
      choice.at("release_key") != approval.at("release_key"))
    throw std::invalid_argument(
        "The file list changed. Inspect the workspace and approve it again.");
  Json plan = {
      {"run_id", run.at("id")},
      {"owner_user_id", owner},
      {"mcp_key_id", ""},
      {"items", Json::array({{{"job_id", job},
                              {"release_key", choice.at("release_key")},
                              {"operator_release",
                               {{"kind", choice.at("kind")},
                                {"inventory", choice.at("inventory")}}},
                              {"state", "pending"}}})},
      {"retained", Json::array()},
      {"state", "preview"}};
  plan["id"] = naim::ComputeSha256Hex(plan.dump());
  if (!store_.LoadControllerSetting(Setting(plan.at("id"))))
    Save(store_, plan);
  return Execute(run.at("id"), plan.at("id"), owner, {}, true);
}
void TrainingStorageLifecycle::Pump(const std::string &lease,
                                    const std::function<void()> &renew) {
  renew_ = renew;
  // Reconcile recorded plans before considering new releases. Only one bounded
  // batch per source run is queued; repeated pumps use the same worker plans.
  for (const auto &record : store_.LoadModelTrainingRunSummaries()) {
    if (renew)
      renew();
    const auto id = record.id;
    const auto setting =
        store_.LoadControllerSetting("training.storage.active." + id);
    if (setting) {
      try {
        PumpPlan(store_, Read(store_, *setting), lease, renew);
      } catch (const std::exception &error) {
        auto plan = Read(store_, *setting);
        plan["state"] = "failed";
        plan["message"] = error.what();
        Save(store_, plan);
      }
    }
  }
  static std::map<std::string, std::chrono::steady_clock::time_point> last;
  const auto now = std::chrono::steady_clock::now();
  if (now - last[store_.db_path()] < std::chrono::minutes(1))
    return;
  last[store_.db_path()] = now;
  std::map<std::string, std::uint64_t> trim_targets;
  std::map<std::string, std::set<std::string>> trim_keep;
  for (const auto &record : store_.LoadModelTrainingRuns(true)) {
    const auto run = Json::parse(record.payload_json);
    if (run.value("control", std::string{}) != "running")
      continue;
    for (const auto &stage : run.at("stages")) {
      const auto wait = stage.value("resource_wait", Json::object());
      if (!wait.contains("node_name") || !wait.contains("required_bytes"))
        continue;
      const auto name = wait.at("node_name").get<std::string>();
      trim_targets[name] =
          std::max(trim_targets[name],
                   wait.at("required_bytes").get<std::uint64_t>() +
                       wait.value("reserved_bytes", std::uint64_t{0}));
      for (const auto &sha : wait.value("keep_versions", Json::array()))
        if (sha.is_string())
          trim_keep[name].insert(sha);
    }
  }
  std::set<std::string> pressure;
  for (const auto &node : TrainingStorageNodes(store_))
    if (node.value("pressure", false) &&
        node.at("measurement_status") == "current" &&
        node.at("policy").at("automatic_cleanup") == true)
      pressure.insert(node.at("node_name"));
  for (const auto &node : TrainingStorageNodes(store_)) {
    const auto name = node.at("node_name").get<std::string>();
    if (node.at("measurement_status") != "current" ||
        node.at("policy").at("automatic_cleanup") != true)
      continue;
    auto target = trim_targets[name];
    if (pressure.contains(name))
      target =
          std::max(target, node.value("reserve_bytes", std::uint64_t{0}) * 2);
    if (target && target <= node.value("total_bytes", std::uint64_t{0}) &&
        target > node.value("free_bytes", std::uint64_t{0}))
      QueueTrainingCacheTrim(store_, name, target, Json(trim_keep[name]),
                             node.value("cache", Json()));
  }
  const auto mode = std::getenv("NAIM_TRAINING_STORAGE_AUTOMATION");
  if (mode && std::string(mode) == "preview")
    return;
  // Inspect one source per maintenance pass. Rotate through eligible sources
  // so historical cleanup cannot hold the workflow control lock indefinitely.
  auto sources = store_.LoadModelTrainingRunSummaries();
  if (const auto cursor =
          store_.LoadControllerSetting("training.storage.scan-after")) {
    const auto previous =
        std::find_if(sources.begin(), sources.end(),
                     [&](const auto &r) { return r.id == *cursor; });
    if (previous != sources.end())
      std::rotate(sources.begin(), std::next(previous), sources.end());
  }
  TrainingArtifacts artifacts(store_);
  for (const auto &record : sources) {
    if (renew)
      renew();
    const auto summary = Json::parse(record.payload_json);
    if (!summary.contains("operator") || summary.value("hidden", false))
      continue;
    const auto pending =
        store_.LoadControllerSetting("training.storage.active." + record.id);
    if (pending && (Read(store_, *pending).at("state") == "running" ||
                    Read(store_, *pending).at("state") == "queued"))
      continue;
    bool candidate = false;
    for (const auto &stage : summary.at("stages"))
      if (Done(stage))
        for (const auto &job_id : stage.at("job_ids")) {
          const auto job = store_.LoadModelTrainingJob(job_id);
          if (job &&
              job->output_root.find("/training/workflows/") !=
                  std::string::npos &&
              artifacts.WorkspaceReleaseState(job->id) != "released" &&
              artifacts.CanRetireWorkspace(job->id) &&
              TrainingStoragePolicy(store_, job->node_name)
                      .at("automatic_cleanup") == true &&
              (!summary.value("workflow_finished", false) ||
               pressure.contains(job->node_name)))
            candidate = true;
        }
    if (!candidate)
      continue;
    const auto record_full = store_.LoadModelTrainingRun(record.id);
    if (!record_full)
      continue;
    const auto run = Json::parse(record_full->payload_json);
    const auto key = run.value("mcp_key_id", std::string{});
    if ((!key.empty() && !McpKeys(store_.db_path()).CanTrainRun(record.id)) ||
        !MayClean(store_, run, key))
      continue;
    store_.UpsertControllerSetting("training.storage.scan-after", record.id);
    auto plan = Preview(run, run.at("operator").at("user_id"), key);
    // An operator must retry a recorded release. A new plan id, or a removed
    // container, must not start it again automatically.
    const bool attempted = std::any_of(
        plan.at("items").begin(), plan.at("items").end(),
        [&](const Json &item) {
          return !artifacts.WorkspaceReleaseState(item.at("job_id")).empty();
        });
    if (attempted || plan.at("items").empty() || plan.at("state") != "preview")
      break;
    plan["automatic"] = true;
    plan["source_was_running"] =
        run.value("control", std::string{}) == "running";
    Save(store_, plan);
    Execute(record.id, plan.at("id"), plan.at("owner_user_id"), key);
    store_.UpsertControllerSetting("training.storage.active." + record.id,
                                   plan.at("id"));
    break;
  }
}
} // namespace naim::controller

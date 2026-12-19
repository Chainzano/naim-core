#include "naim/control/training/training_controller_checks.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/training/training_artifacts.h"

#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_controller_link.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/control/training/training_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/sqlite_store_support.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <regex>
#include <set>
#include <stdexcept>
#include <utility>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;
using naim::sqlite_store_support::Exec;
using naim::sqlite_store_support::ToColumnText;
using Database = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

Database Open(const std::string &path) {
  sqlite3 *raw = nullptr;
  const std::filesystem::path requested(path);
  if (std::filesystem::is_symlink(requested))
    throw std::invalid_argument("Use a regular private controller database.");
  const auto parent = requested.parent_path().empty()
                          ? std::filesystem::current_path()
                          : std::filesystem::canonical(requested.parent_path());
  const auto resolved = (parent / requested.filename()).string();
  const auto status = sqlite3_open_v2(
      resolved.c_str(), &raw,
      SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW,
      nullptr);
  Database database(raw, sqlite3_close);
  if (status != SQLITE_OK)
    throw std::runtime_error("Controller check storage is unavailable.");
  sqlite3_busy_timeout(raw, 5000);
  return database;
}

Json Read(const std::string &database, const std::string &peer,
          const std::string &job, const std::string &direction) {
  auto db = Open(database);
  Statement query(db.get(),
                  "SELECT payload_json FROM training_controller_checks "
                  "WHERE peer=?1 AND source_request=?2 AND direction=?3");
  query.BindText(1, peer);
  query.BindText(2, job);
  query.BindText(3, direction);
  return query.StepRow() ? Json::parse(ToColumnText(query.raw(), 0))
                         : Json(nullptr);
}

void Save(const std::string &database, const std::string &peer,
          const std::string &job, const std::string &direction,
          const Json &value) {
  auto db = Open(database);
  Statement write(
      db.get(), "INSERT INTO training_controller_checks "
                "(peer,source_request,direction,payload_json,updated_at) "
                "VALUES(?1,?2,?3,?4,CURRENT_TIMESTAMP) "
                "ON CONFLICT(peer,source_request,direction) DO UPDATE SET "
                "payload_json=CASE WHEN excluded.direction='send' THEN "
                "json_patch(training_controller_checks.payload_json,excluded."
                "payload_json) "
                "ELSE excluded.payload_json END,updated_at=CURRENT_TIMESTAMP");
  write.BindText(1, peer);
  write.BindText(2, job);
  write.BindText(3, direction);
  write.BindText(4, value.dump());
  write.StepDone();
}

std::string PeerId(const Json &peer) {
  return peer.at("identity").at("fingerprint").get<std::string>();
}
std::string OwnId(const std::string &database) {
  return TrainingControllerLink(database).PublicIdentity().at("fingerprint");
}
std::string CheckJob(const std::string &peer,
                     const std::string &source_request) {
  if (!std::regex_match(source_request, std::regex("[A-Za-z0-9_-]{1,128}")))
    throw std::invalid_argument("Use a valid source check request identifier.");
  return "rc-" +
         naim::ComputeSha256Hex(peer + "/" + source_request).substr(0, 48);
}
std::string RequestId(const Json &spec) {
  return "check-" +
         naim::ComputeSha256Hex(spec.at("run_id").get<std::string>() + "/" +
                                spec.at("stage_id").get<std::string>() + "/" +
                                std::to_string(spec.at("attempt").get<int>()))
             .substr(0, 48);
}
bool SourceCurrent(ControllerStore &store, const Json &spec) {
  const auto saved = store.LoadModelTrainingRun(spec.at("run_id"));
  if (!saved)
    return false;
  const auto run = Json::parse(saved->payload_json);
  if (run.value("control", std::string{}) != "running" ||
      run.value("hidden", false) ||
      run.at("experiment_budget_id") != spec.at("budget_id") ||
      run.at("budget").at("limit_hours") != spec.at("run_limit_hours"))
    return false;
  for (const auto &stage : run.at("stages"))
    if (stage.at("key") == spec.at("stage_id"))
      return stage.value("attempt", 0) == spec.at("attempt") &&
             stage.value("manual_status", std::string("pending")) == "pending";
  return false;
}
bool Contains(const Json &items, const Json &value) {
  return std::find(items.begin(), items.end(), value) != items.end();
}

Json Runtime(ControllerStore &store, const Json &peer, const Json &spec) {
  if (!peer.at("policy").at("receive_checks").get<bool>() ||
      !Contains(peer.at("policy").at("nodes"), spec.at("node_name")))
    throw std::invalid_argument(
        "This controller has not approved the target check node.");
  const Json requested = {{"executor", spec.at("executor")},
                          {"operation", spec.at("operation")},
                          {"image", spec.at("image")},
                          {"platform", spec.at("platform")},
                          {"action", spec.at("check_action")}};
  if (!Contains(peer.at("policy").at("runtimes"), requested))
    throw std::invalid_argument("The immutable check runtime is not approved.");
  const auto binding = TrainingExecutorOperation(
      TrainingExecutors(store),
      "runtime." + spec.at("executor").get<std::string>() + "." +
          spec.at("operation").get<std::string>());
  if (binding.at("executor").contains("controller_check") ||
      binding.at("executor").at("image") != spec.at("image") ||
      binding.at("operation").value("check_action", std::string{}) !=
          spec.at("check_action").get<std::string>() ||
      !binding.at("operation").at("resources").at("gpu").get<bool>())
    throw std::invalid_argument(
        "Select a registered CUDA loading or evaluation operation.");
  const auto ids = spec.at("gpu_ids");
  if (!binding.at("operation").at("resources").value("distributed", false) &&
      ids.size() > 1)
    throw std::invalid_argument(
        "This registered check operation uses one GPU.");
  if (!ids.is_array() || ids.empty() ||
      ids.size() > peer.at("policy").at("max_gpus"))
    throw std::invalid_argument("Choose an approved bounded GPU count.");
  std::set<std::string> unique;
  for (const auto &id : ids)
    if (!id.is_string() ||
        !std::regex_match(id.get<std::string>(), std::regex("[0-9]+")) ||
        !unique.insert(id).second)
      throw std::invalid_argument("Choose distinct target GPU identifiers.");
  const auto maximum = spec.at("maximum_gpu_ms");
  if (!maximum.is_number_integer() || maximum < ids.size() * 10000 ||
      maximum > peer.at("policy").at("max_gpu_ms"))
    throw std::invalid_argument(
        "The check exceeds its approved GPU allocation bound.");
  return binding;
}
bool SendingAllowed(const Json &peer, const Json &spec) {
  const Json runtime = {{"executor", spec.at("executor")},
                        {"operation", spec.at("operation")},
                        {"image", spec.at("image")},
                        {"platform", spec.at("platform")},
                        {"action", spec.at("check_action")}};
  const auto &policy = peer.at("policy");
  return policy.at("send_checks").get<bool>() &&
         Contains(policy.at("runtimes"), runtime) &&
         Contains(policy.at("nodes"), spec.at("node_name")) &&
         spec.at("maximum_gpu_ms") <= policy.at("max_gpu_ms") &&
         spec.at("gpu_ids").size() <= policy.at("max_gpus");
}
Json CanonicalInputs(ControllerStore &store, const Json &inputs) {
  TrainingArtifacts versions(store);
  Json artifacts = Json::object();
  std::size_t count = 0;
  std::function<Json(const Json &, std::size_t)> bind;
  bind = [&](const Json &value, std::size_t depth) -> Json {
    if (depth >= 32 || ++count > 65536)
      throw std::invalid_argument(
          "The controller check input tree is too large.");
    if (value.is_object() && value.contains("artifact_contract_version")) {
      const auto sha = value.at("sha256").get<std::string>();
      if (artifacts.contains(sha))
        return WithTrainingWorkflowOrigin(artifacts.at(sha), value);
      if (artifacts.size() >= 4096)
        throw std::invalid_argument(
            "The check needs too many artifact versions.");
      auto selected = versions.Resolve(sha, "", false);
      if (selected.at("kind") != value.at("kind") ||
          selected.at("format") != value.at("format"))
        throw std::invalid_argument(
            "The selected check input differs from its registered version.");
      const auto publication = selected.at("storage_publication");
      if (publication.value("type", std::string{}) != "files-v2" ||
          publication.value("status", std::string{}) != "verified")
        throw std::invalid_argument(
            "Publish checked input files on storage before a remote check.");
      selected["dependency_bindings"] =
          bind(selected.at("dependency_bindings"), depth + 1);
      artifacts[sha] = selected;
      return WithTrainingWorkflowOrigin(std::move(selected), value);
    }
    auto result = value;
    if (value.is_object() || value.is_array())
      for (auto it = result.begin(); it != result.end(); ++it)
        it.value() = bind(it.value(), depth + 1);
    return result;
  };
  auto resolved = bind(inputs, 0);
  return {{"inputs", resolved}, {"artifacts", artifacts}};
}
} // namespace

Json TrainingGraphExecutors(ControllerStore &store) {
  auto result = TrainingExecutors(store);
  TrainingControllerLink link(store.db_path());
  for (const auto &peer : link.Peers()) {
    if (!peer.at("active").get<bool>() ||
        !peer.at("policy").at("send_checks").get<bool>())
      continue;
    const auto fingerprint = PeerId(peer);
    const auto saved = store.LoadControllerSetting(
        "training.controller-capabilities." + fingerprint);
    if (!saved)
      continue;
    const auto capabilities = Json::parse(*saved);
    for (const auto &offered : capabilities.at("runtimes")) {
      const auto allowed = offered.at("runtime");
      if (!Contains(peer.at("policy").at("runtimes"), allowed))
        continue;
      auto manifest = offered.at("executor");
      ValidateTrainingExecutor(manifest);
      auto operation = offered.at("operation");
      if (manifest.at("id") != allowed.at("executor") ||
          manifest.at("image") != allowed.at("image") ||
          operation.at("id") != allowed.at("operation") ||
          operation.value("check_action", std::string{}) !=
              allowed.at("action").get<std::string>() ||
          !operation.at("resources").at("gpu").get<bool>() ||
          std::any_of(
              operation.at("outputs").begin(), operation.at("outputs").end(),
              [](const Json &port) { return port.at("type") != "report"; }))
        continue;
      Json nodes = Json::array();
      for (const auto &node : capabilities.at("nodes"))
        if (Contains(peer.at("policy").at("nodes"), node.at("node_name")))
          nodes.push_back(node);
      if (nodes.empty())
        continue;
      const auto original = manifest.at("id");
      manifest["id"] =
          "remote-" + naim::ComputeSha256Hex(
                          fingerprint + "/" + original.get<std::string>() +
                          "/" + operation.at("id").get<std::string>() + "/" +
                          allowed.at("platform").get<std::string>())
                          .substr(0, 32);
      manifest["label"] = operation.at("label").get<std::string>() + " · " +
                          peer.at("name").get<std::string>();
      if (manifest.at("label").get<std::string>().size() > 120)
        manifest["label"] = peer.at("name");
      operation["label"] = manifest.at("label");
      manifest["operations"] = Json::array({operation});
      manifest.erase("plans");
      manifest["controller_check"] = {
          {"fingerprint", fingerprint},
          {"executor", original},
          {"platform", allowed.at("platform")},
          {"name", peer.at("name")},
          {"nodes", nodes},
          {"max_gpu_ms",
           std::min(peer.at("policy").at("max_gpu_ms").get<std::int64_t>(),
                    capabilities.at("max_gpu_ms").get<std::int64_t>())},
          {"max_gpus", std::min(peer.at("policy").at("max_gpus").get<int>(),
                                capabilities.at("max_gpus").get<int>())}};
      ValidateTrainingExecutor(manifest);
      if (std::none_of(result.begin(), result.end(), [&](const Json &item) {
            return item.at("id") == manifest.at("id");
          }))
        result.push_back(manifest);
    }
  }
  return result;
}

void ValidateTrainingControllerCheckTarget(ControllerStore &store,
                                           const Json &spec) {
  const auto peer = TrainingControllerLink(store.db_path())
                        .Peer(spec.at("controller_fingerprint"));
  if (!SendingAllowed(peer, spec))
    throw std::invalid_argument(
        "Choose an approved controller, node, runtime and GPU bound.");
}

TrainingControllerChecks::TrainingControllerChecks(std::string database,
                                                   std::string artifacts,
                                                   Exchange exchange)
    : database_(std::move(database)), artifacts_(std::move(artifacts)),
      exchange_(std::move(exchange)) {
  TrainingControllerLink identity(database_);
  auto db = Open(database_);
  Exec(
      db.get(),
      "CREATE TABLE IF NOT EXISTS training_controller_checks("
      "peer TEXT NOT NULL,source_request TEXT NOT NULL,direction TEXT NOT NULL "
      "CHECK(direction IN ('send','receive')),payload_json TEXT NOT NULL,"
      "updated_at TEXT NOT NULL,PRIMARY KEY(peer,source_request,direction))");
  if (!exchange_)
    exchange_ = [database = database_](const std::string &peer,
                                       const Json &message) {
      Json result;
      try {
        result = TrainingControllerLink(database)
                     .Exchange(peer, message)
                     .at("payload");
      } catch (const std::exception &) {
        throw TrainingControllerUnavailable(
            "The target controller is unavailable. The recorded check will "
            "retry when the connection returns.");
      }
      if (result.contains("error"))
        throw std::invalid_argument(result.at("error").get<std::string>());
      return result;
    };
}

Json TrainingControllerChecks::Prepare(const Json &peer, const Json &message) {
  const auto origin = PeerId(peer);
  const auto source_request =
      message.at("source_request_id").get<std::string>();
  const auto job_id = CheckJob(origin, source_request);
  const auto spec = message.at("spec");
  if (spec.at("controller_fingerprint") != OwnId(database_))
    throw std::invalid_argument(
        "The check specification addresses a different target controller.");

  ControllerStore store(database_);
  const auto binding = Runtime(store, peer, spec);
  const auto prior = Read(database_, origin, source_request, "receive");
  if (!prior.is_null()) {
    if (prior.at("spec") != spec)
      throw std::invalid_argument(
          "The prepared check already identifies different inputs or limits.");
    if (prior.contains("assignment_id"))
      return Status(peer, message);
  }
  const auto host = store.LoadRegisteredHost(spec.at("node_name"));
  if (!host || host->registration_state != "registered")
    throw std::invalid_argument(
        "The target check node is not registered here.");
  const auto capabilities = Json::parse(host->capabilities_json);
  const auto storage = capabilities.at("storage_root").get<std::string>();
  if (!std::filesystem::path(storage).is_absolute() || storage == "/")
    throw std::invalid_argument(
        "The target check node needs a dedicated storage root.");
  const auto root = (std::filesystem::path(storage) /
                     "training/controller-checks" / origin / job_id)
                        .string();
  auto preparation = prior;
  if (preparation.is_null()) {
    const auto sources =
        exchange_(origin, {{"action", "checks.inputs"},
                           {"source_request_id", source_request}});
    preparation = {{"spec", spec},
                   {"sources", sources},
                   {"node_name", host->node_name},
                   {"source_request_id", source_request},
                   {"source_controller", origin}};
    Save(database_, origin, source_request, "receive", preparation);
  }
  if (!preparation.at("sources").at("artifacts").empty()) {
    HostAssignment copy;
    copy.node_name = host->node_name;
    copy.plane_name = "controller-check-inputs:" + job_id;
    copy.assignment_type = "controller-check-inputs";
    copy.desired_generation = 1;
    copy.max_attempts = 3;
    copy.artifacts_root = artifacts_;
    copy.desired_state_json =
        Json{{"source_controller", origin},
             {"source_request_id", source_request},
             {"spec_sha256", naim::ComputeSha256Hex(spec.dump())},
             {"output_root", root + "/input-copy"},
             {"sources", preparation.at("sources")}}
            .dump();
    const int copy_id = store.EnsureHostAssignment(copy);
    if (preparation.contains("copy_assignment_id") &&
        preparation.at("copy_assignment_id") != copy_id)
      throw std::runtime_error("The input copy assignment identity changed.");
    preparation["copy_assignment_id"] = copy_id;
    Save(database_, origin, source_request, "receive", preparation);
    const auto current = store.LoadHostAssignment(copy_id);
    if (!current || current->desired_state_json != copy.desired_state_json)
      throw std::invalid_argument(
          "The input copy already belongs to different content.");
    if (current->status != HostAssignmentStatus::Applied)
      return Status(peer, message);
    TrainingArtifacts(store).RegisterControllerInputs(copy_id);
  }
  auto local_inputs = preparation.at("sources").at("inputs");
  std::function<void(Json &)> localize = [&](Json &value) {
    if (value.is_object() && value.contains("artifact_contract_version")) {
      value = TrainingArtifacts(store).Resolve(value.at("sha256"),
                                               host->node_name, true);
      return;
    }
    if (value.is_object() || value.is_array())
      for (auto &child : value)
        localize(child);
  };
  localize(local_inputs);
  Json config = {
      {"executor_manifest", binding.at("executor")},
      {"executor_operation", spec.at("operation")},
      {"executor_parameters",
       TrainingExecutorParameters(binding.at("operation"),
                                  spec.at("parameters"))},
      {"executor_inputs", local_inputs},
      {"gpu_ids", spec.at("gpu_ids")},
      {"min_free_disk_bytes", binding.at("operation")
                                      .at("resources")
                                      .at("min_disk_mb")
                                      .get<std::uint64_t>() *
                                  1024 * 1024},
      {"min_free_gpu_mib",
       binding.at("operation").at("resources").at("min_gpu_memory_mb")},
      {"min_free_host_mib",
       binding.at("operation").at("resources").at("min_host_memory_mb")},
      {"training_image", spec.at("image")},
      {"completion_policy", "until_result"},
      {"workflow_limit_reason", "gpu_budget"},
      {"gpu_lease_id", ""},
      {"controller_check_spec_sha256", naim::ComputeSha256Hex(spec.dump())},
      {"controller_budget_source", origin},
      {"controller_source_request", source_request}};
  PrepareTrainingExecutorInputs(store, host->node_name, root,
                                config["executor_inputs"], config, true);
  const Json job_request{
      {"id", job_id},
      {"method", "executor_run"},
      {"runner_profile", "naim-executor"},
      {"node_name", host->node_name},
      {"output_name", spec.at("name")},
      {"output_root", root},
      {"base_model_path", config.at("executor_inputs")
                              .value("model", Json::object())
                              .value("path", root)},
      {"dataset_source", config.at("executor_inputs")
                             .value("dataset", Json::object())
                             .value("path", root)},
      {"dataset_format", "artifact"},
      {"training_config",
       config}};
  ControllerRequestSupport support;
  TrainingService service(support, {});
  if (const auto existing = store.LoadModelTrainingJob(job_id)) {
    const auto saved = Json::parse(existing->training_config_json);
    if (existing->node_name != host->node_name ||
        existing->output_root != root ||
        saved.value("controller_check_spec_sha256", std::string{}) !=
            naim::ComputeSha256Hex(spec.dump()) ||
        saved.value("controller_budget_source", std::string{}) != origin ||
        saved.value("controller_source_request", std::string{}) !=
            source_request)
      throw std::invalid_argument(
          "The target job identity already belongs to different work.");
    service.EnsureHeldControllerCheck(store, *existing, artifacts_);
  } else {
    const auto created =
        service.CreateJob(TrainingCaller::Component("training.controller-checks"), database_,
                          artifacts_, job_request, HostAssignmentStatus::Held);
    if (created.outcome != ServiceOutcome::Accepted)
      throw std::runtime_error(
          "The target controller could not prepare this check: " +
          TrainingService::FailureMessage(created, "unknown error"));
  }
  const auto assignments = store.LoadHostAssignments(
      host->node_name, std::nullopt, "training:" + job_id);
  if (assignments.size() != 1)
    throw std::runtime_error(
        "The target check must retain one assignment identity.");
  const Json prepared = {{"spec", spec},
                         {"job_id", job_id},
                         {"assignment_id", assignments.front().id},
                         {"node_name", host->node_name},
                         {"source_request_id", source_request},
                         {"source_controller", origin}};
  auto complete = prepared;
  if (preparation.contains("copy_assignment_id"))
    complete["copy_assignment_id"] = preparation.at("copy_assignment_id");
  Save(database_, origin, source_request, "receive", complete);
  return Status(peer, message);
}

Json TrainingControllerChecks::Status(const Json &peer, const Json &message) {
  const auto origin = PeerId(peer);
  const auto request = message.at("source_request_id").get<std::string>();
  const auto prepared = Read(database_, origin, request, "receive");
  if (prepared.is_null())
    throw std::out_of_range("The prepared controller check is unavailable.");
  ControllerStore store(database_);
  if (!prepared.contains("assignment_id")) {
    const auto copy =
        prepared.contains("copy_assignment_id")
            ? store.LoadHostAssignment(prepared.at("copy_assignment_id"))
            : std::optional<HostAssignment>{};
    const bool failed =
        copy && (copy->status == HostAssignmentStatus::Failed ||
                 copy->status == HostAssignmentStatus::Superseded);
    return {{"state", failed ? "failed" : "preparing_inputs"},
            {"source_request_id", request},
            {"controller_fingerprint", OwnId(database_)},
            {"node_name", prepared.at("node_name")},
            {"copy_assignment_id", copy ? Json(copy->id) : Json(nullptr)},
            {"spec_sha256", naim::ComputeSha256Hex(prepared.at("spec").dump())},
            {"error_message", copy ? copy->status_message : ""}};
  }
  const auto job = store.LoadModelTrainingJob(prepared.at("job_id"));
  const auto assignment =
      store.LoadHostAssignment(prepared.at("assignment_id"));
  if (!job || !assignment ||
      assignment->node_name != prepared.at("node_name").get<std::string>() ||
      assignment->plane_name != "training:" + job->id)
    throw std::runtime_error(
        "The target check assignment no longer matches its preparation.");
  std::string state = job->status;
  Json report = Json::object();
  if (assignment->status == HostAssignmentStatus::Held)
    state = "prepared";
  else if (assignment->status == HostAssignmentStatus::Claimed)
    state = job->status == "stopping" ? "stopping" : "running";
  else if (assignment->status == HostAssignmentStatus::Applied) {
    const auto progress = Json::parse(assignment->progress_json);
    report = progress.value("report", Json::object());
    if (report.value("job_id", std::string{}) != job->id ||
        report.value("assignment_id", -1) != assignment->id)
      throw std::runtime_error(
          "The completed check has no matching worker receipt.");
    state = report.value("status", std::string("failed"));
  } else if (assignment->status == HostAssignmentStatus::Failed ||
             assignment->status == HostAssignmentStatus::Superseded)
    state = "failed";
  const auto progress = Json::parse(assignment->progress_json);
  const bool unstarted =
      assignment->attempt_count == 0 &&
      assignment->status == HostAssignmentStatus::Superseded &&
      progress.value("controller_check_unstarted", false);
  if (unstarted)
    state = "stopped";
  return {{"state", state},
          {"unstarted", unstarted},
          {"source_request_id", request},
          {"job_id", job->id},
          {"assignment_id", assignment->id},
          {"node_name", job->node_name},
          {"controller_fingerprint", OwnId(database_)},
          {"spec_sha256", naim::ComputeSha256Hex(prepared.at("spec").dump())},
          {"report", report},
          {"progress", Json::parse(assignment->progress_json)},
          {"error_message", assignment->status_message}};
}

Json TrainingControllerChecks::Commit(const Json &peer, const Json &message) {
  const auto origin = PeerId(peer);
  const auto request = message.at("source_request_id").get<std::string>();
  const auto prepared = Read(database_, origin, request, "receive");
  if (prepared.is_null())
    throw std::out_of_range(
        "Prepare the check before binding its GPU allocation.");
  ControllerStore store(database_);
  const auto binding = Runtime(store, peer, prepared.at("spec"));
  (void)binding;
  const auto lease = message.at("lease");
  const auto node = prepared.at("node_name").get<std::string>();
  const auto assignment_id = prepared.at("assignment_id").get<int>();
  if (!std::regex_match(lease.at("id").get<std::string>(),
                        std::regex("[a-f0-9]{32}")) ||
      lease.at("state") != "queued" ||
      lease.at("assignment_id") != assignment_id ||
      lease.at("job_id") != prepared.at("job_id") ||
      lease.at("budget_id") != prepared.at("spec").at("budget_id") ||
      lease.at("run_id") != prepared.at("spec").at("run_id") ||
      lease.at("node_name") != OwnId(database_) + "/" + node ||
      lease.at("gpu_count") != prepared.at("spec").at("gpu_ids").size() ||
      lease.at("maximum_gpu_ms") > prepared.at("spec").at("maximum_gpu_ms") ||
      lease.at("maximum_gpu_ms") < lease.at("gpu_count").get<int>() * 10000LL)
    throw std::invalid_argument(
        "The source GPU lease does not bind this target assignment and limit.");
  auto job = store.LoadModelTrainingJob(prepared.at("job_id"));
  auto assignment = store.LoadHostAssignment(assignment_id);
  if (!job || !assignment)
    throw std::out_of_range("The target check is unavailable.");
  auto config = Json::parse(job->training_config_json);
  if (assignment->status != HostAssignmentStatus::Held) {
    if (config.value("gpu_lease_id", std::string{}) !=
        lease.at("id").get<std::string>())
      throw std::invalid_argument(
          "The target check already has a different GPU allocation.");
    return Status(peer, message);
  }
  config["gpu_lease_id"] = lease.at("id");
  config["experiment_budget_id"] = lease.at("budget_id");
  config["workflow_deadline_seconds"] =
      lease.at("maximum_gpu_ms").get<double>() /
      lease.at("gpu_count").get<int>() / 1000;

  job->training_config_json = config.dump();
  store.UpsertModelTrainingJob(
      *job); // A crash here leaves the assignment held.
  auto payload = Json::parse(assignment->desired_state_json);
  payload["training_config"] = config;
  auto db = Open(database_);
  Statement release(db.get(),
                    "UPDATE host_assignments SET desired_state_json=?2,"
                    "status='pending',updated_at=CURRENT_TIMESTAMP WHERE id=?1 "
                    "AND status='held'");
  release.BindInt(1, assignment_id);
  release.BindText(2, payload.dump());
  release.StepDone();
  return Status(peer, message);
}

Json TrainingControllerChecks::InputSources(const Json &peer,
                                            const Json &message) {
  const auto target = PeerId(peer);
  const auto request = message.at("source_request_id").get<std::string>();
  const auto sent = Read(database_, target, request, "send");
  ControllerStore store(database_);
  if (sent.is_null() || !SendingAllowed(peer, sent.at("spec")) ||
      !SourceCurrent(store, sent.at("spec")))
    throw std::invalid_argument("The source run does not permit this check to "
                                "read its selected inputs.");
  const auto cached = sent.value("file_inputs", Json(nullptr));
  if (!cached.is_null())
    return cached;
  const auto inputs = CanonicalInputs(store, sent.at("spec").at("inputs"));
  auto db = Open(database_);
  Statement cache(
      db.get(), "UPDATE training_controller_checks SET "
                "payload_json=json_set(payload_json,'$.file_inputs',json(?3)) "
                "WHERE peer=?1 AND source_request=?2 AND direction='send'");
  cache.BindText(1, target);
  cache.BindText(2, request);
  cache.BindText(3, inputs.dump());
  cache.StepDone();
  return inputs;
}

Json TrainingControllerChecks::InputTicket(const Json &peer,
                                           const Json &message) {
  const auto sources = InputSources(peer, message);
  const auto sha = message.at("sha256").get<std::string>();
  if (!sources.at("artifacts").contains(sha))
    throw std::invalid_argument(
        "The file grant must belong to a selected check input or dependency.");
  const auto descriptor = sources.at("artifacts").at(sha);
  const auto publication = descriptor.at("storage_publication");
  const auto node = publication.at("node_name").get<std::string>();
  std::string endpoint;
  for (const auto &source :
       peer.at("policy").value("file_sources", Json::array()))
    if (source.at("node_name") == node)
      endpoint = source.at("endpoint");
  if (endpoint.empty())
    throw std::invalid_argument("Approve a data endpoint for this storage node "
                                "in the controller link.");
  ControllerStore store(database_);
  const auto host = store.LoadRegisteredHost(node);
  if (!host || host->registration_state != "registered" ||
      host->session_state != "connected" ||
      (!host->storage_role_enabled && host->derived_role != "storage"))
    throw std::invalid_argument("Connect the approved source storage node "
                                "before copying check inputs.");
  const std::filesystem::path root(Json::parse(host->capabilities_json)
                                       .at("storage_root")
                                       .get<std::string>());
  const auto payload =
      publication.at("payload_relative_path").get<std::string>();
  const auto manifest =
      publication.at("manifest_relative_path").get<std::string>();
  const auto prefix = "training/artifacts/v2/" + sha + "/payload";
  const auto kind = publication.at("payload_kind").get<std::string>();
  if ((kind != "file" && kind != "directory") ||
      (kind == "directory" && payload != prefix) ||
      (kind == "file" && payload == prefix) || !root.is_absolute() ||
      root == "/" || root.lexically_normal() != root ||
      (payload != prefix &&
       (std::filesystem::path(payload).parent_path().generic_string() !=
            prefix ||
        std::filesystem::path(payload).filename().empty())) ||
      std::filesystem::path(payload).lexically_normal().generic_string() !=
          payload ||
      manifest != "training/artifacts/manifests/" +
                      descriptor.at("manifest_sha256").get<std::string>() +
                      ".json")
    throw std::invalid_argument(
        "The selected input has no bounded canonical content paths.");
  naim::FileTransferTicketRecord ticket;
  ticket.ticket_id = naim::RandomTokenBase64(32);
  ticket.source_node_name = node;
  ticket.requester_controller_fingerprint = PeerId(peer);
  ticket.source_paths_json =
      Json::array({(root / payload).string(), (root / manifest).string()})
          .dump();
  ticket.expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(600);
  ticket.max_chunk_bytes = 4ULL * 1024 * 1024;
  store.InsertFileTransferTicket(ticket);
  return {{"status", "issued"},
          {"ticket_id", ticket.ticket_id},
          {"requester_kind", "controller"},
          {"requester_controller_fingerprint", PeerId(peer)},
          {"source_node_name", node},
          {"source_paths", Json::parse(ticket.source_paths_json)},
          {"source_endpoint", endpoint},
          {"expires_at", ticket.expires_at},
          {"max_chunk_bytes", ticket.max_chunk_bytes},
          {"artifact", descriptor}};
}

Json TrainingControllerChecks::Stop(const Json &peer, const Json &message) {
  const auto origin = PeerId(peer);
  const auto request = message.at("source_request_id").get<std::string>();
  const auto prepared = Read(database_, origin, request, "receive");
  if (prepared.is_null())
    throw std::out_of_range("The target check is unavailable.");
  ControllerStore store(database_);
  if (!prepared.contains("assignment_id")) {
    store.SupersedeHostAssignmentsForPlane(
        "controller-check-inputs:" + CheckJob(origin, request),
        "Source controller stopped the input copy");
    auto result = Status(peer, message);
    result["state"] = "stopped";
    result["unstarted"] = true;
    return result;
  }
  auto job = store.LoadModelTrainingJob(prepared.at("job_id"));
  if (!job)
    throw std::out_of_range("The target check job is unavailable.");
  auto db = Open(database_);
  Statement cancel(
      db.get(),
      "UPDATE host_assignments SET status='superseded',"
      "status_message='Controller check cancelled before worker claim',"
      "progress_json='{\"controller_check_unstarted\":true}',updated_at="
      "CURRENT_TIMESTAMP "
      "WHERE id=?1 AND status IN ('held','pending') AND attempt_count=0");
  cancel.BindInt(1, prepared.at("assignment_id"));
  cancel.StepDone();
  const auto snapshot = Status(peer, message);
  if (snapshot.at("unstarted").get<bool>()) {
    job->status = job->phase = "stopped";
    store.UpsertModelTrainingJob(*job);
    return snapshot;
  }
  if (job->status == "queued" || job->status == "running" ||
      job->status == "stopping") {
    ControllerRequestSupport support;
    TrainingService service(support, {});
    const auto stopped =
        service.UpdateJobStatus(TrainingCaller::Component("training.controller-checks"),
                                database_, job->id, "stopping", "stopping");
    if (stopped.outcome != ServiceOutcome::Ok)
      throw std::runtime_error("The target worker stop request was refused.");
  }
  return Status(peer, message);
}

Json TrainingControllerChecks::Inspect(const Json &spec) {
  const auto target = spec.at("controller_fingerprint").get<std::string>();
  const auto id = RequestId(spec);
  const auto sent = Read(database_, target, id, "send");
  if (sent.is_null() || sent.at("spec") != spec)
    throw std::invalid_argument(
        "The controller check has no matching recorded request.");
  const auto result = exchange_(
      target, {{"action", "checks.status"}, {"source_request_id", id}});
  if (result.at("controller_fingerprint") != target ||
      result.at("source_request_id") != id ||
      result.at("spec_sha256") != naim::ComputeSha256Hex(spec.dump()) ||
      result.at("node_name") != spec.at("node_name") ||
      (sent.contains("prepared") &&
       result.at("assignment_id") != sent.at("prepared").at("assignment_id")))
    throw std::runtime_error(
        "The target check status lost its actual assignment binding.");
  return result;
}

Json TrainingControllerChecks::Cancel(const Json &spec) {
  std::lock_guard<std::recursive_mutex> control(TrainingService::Mutex());
  const auto target = spec.at("controller_fingerprint").get<std::string>();
  const auto request = RequestId(spec);
  const auto sent = Read(database_, target, request, "send");
  if (sent.is_null())
    return {{"state", "stopped"}, {"unstarted", true}};
  const auto result = exchange_(
      target, {{"action", "checks.stop"}, {"source_request_id", request}});
  if (result.at("controller_fingerprint") != target ||
      result.at("source_request_id") != request ||
      (sent.contains("prepared") ? result.at("assignment_id") !=
                                       sent.at("prepared").at("assignment_id")
                                 : (!sent.contains("copy_assignment_id") ||
                                    result.at("copy_assignment_id") !=
                                        sent.at("copy_assignment_id"))))
    throw std::runtime_error(
        "The stop receipt lost its target assignment binding.");
  if (result.value("unstarted", false) && sent.contains("lease_id")) {
    TrainingBudgetLedger ledger(database_);
    const auto prepared = sent.at("prepared");
    ledger.ReleaseUnstarted(
        sent.at("lease_id"), prepared.at("assignment_id"),
        target + "/" + prepared.at("node_name").get<std::string>(),
        "controller-stop:" + target + ":" +
            std::to_string(prepared.at("assignment_id").get<int>()));
  }
  return result;
}

Json TrainingControllerChecks::Budget(const Json &peer, const Json &message) {
  const auto target = PeerId(peer);
  const auto request = message.at("source_request_id").get<std::string>();
  const auto sent = Read(database_, target, request, "send");
  if (sent.is_null() || !sent.contains("prepared") ||
      !sent.contains("lease_id"))
    throw std::out_of_range(
        "No bound source allocation exists for this controller check.");
  const auto prepared = sent.at("prepared");
  const auto change = message.at("exchange");
  const auto assignment = prepared.at("assignment_id").get<int>();
  if (change.at("assignment_id") != assignment ||
      change.at("lease_id") != sent.at("lease_id"))
    throw std::invalid_argument(
        "The remote GPU receipt belongs to a different assignment.");
  TrainingBudgetLedger ledger(database_);
  const auto before = ledger.Lease(sent.at("lease_id"));
  const auto node = target + "/" + prepared.at("node_name").get<std::string>();
  if (before.at("assignment_id") != assignment ||
      before.at("job_id") != prepared.at("job_id") ||
      before.at("node_name") != node ||
      before.at("budget_id") != sent.at("spec").at("budget_id") ||
      before.at("run_id") != sent.at("spec").at("run_id"))
    throw std::invalid_argument(
        "The remote GPU receipt does not match its source allocation.");
  const auto action = change.at("action").get<std::string>();
  Json result;
  if (action == "activate") {
    ControllerStore store(database_);
    if (!SendingAllowed(peer, sent.at("spec")) ||
        !SourceCurrent(store, sent.at("spec")))
      throw TrainingBudgetConflict(
          "The source run is stopped; this check cannot allocate a GPU.");
    result = ledger.Activate(before.at("id"), assignment, node);
  } else if (action == "renew_queued") {
    ledger.RenewQueued(before.at("id"), assignment, node,
                       prepared.at("job_id"));
    result = ledger.Lease(before.at("id"));
  } else if (action == "observe" || action == "settle" ||
             action == "release_unstarted") {
    if (!change.at("gpu_ms").is_number_integer())
      throw std::invalid_argument(
          "Report integer GPU allocation milliseconds.");
    if (action == "observe")
      result = ledger.Observe(before.at("id"), assignment, change.at("gpu_ms"));
    else if (action == "settle")
      result = ledger.Settle(before.at("id"), assignment, change.at("gpu_ms"),
                             change.at("receipt_id"));
    else {
      if (change.at("gpu_ms") != 0)
        throw std::invalid_argument(
            "An unstarted check must report zero GPU use.");
      result = ledger.ReleaseUnstarted(before.at("id"), assignment, node,
                                       change.at("receipt_id"));
    }
  } else
    throw std::invalid_argument(
        "Use a supported GPU allocation exchange action.");
  // Present the actual local node to its worker. The source ledger retains the
  // qualified target-controller identity and the same real assignment number.
  result["qualified_node_name"] = result.at("node_name");
  result["node_name"] = prepared.at("node_name");
  result["source_controller_fingerprint"] = OwnId(database_);
  return {{"lease", result}};
}

Json TrainingControllerChecks::WorkerInputs(const std::string &node,
                                            int assignment_id,
                                            const Json &request) {
  ControllerStore store(database_);
  const auto assignment = store.LoadHostAssignment(assignment_id);
  if (!assignment || assignment->node_name != node ||
      assignment->assignment_type != "controller-check-inputs" ||
      assignment->status != HostAssignmentStatus::Claimed)
    throw std::invalid_argument(
        "Claim the input copy assigned to this worker.");
  const auto payload = Json::parse(assignment->desired_state_json);
  const auto origin = payload.at("source_controller").get<std::string>();
  const auto id = payload.at("source_request_id").get<std::string>();
  const auto prepared = Read(database_, origin, id, "receive");
  if (prepared.is_null() ||
      prepared.at("copy_assignment_id") != assignment_id ||
      naim::ComputeSha256Hex(prepared.at("spec").dump()) !=
          payload.at("spec_sha256").get<std::string>())
    throw std::invalid_argument(
        "The input copy has no matching controller preparation.");
  Runtime(store, TrainingControllerLink(database_).Peer(origin),
          prepared.at("spec"));
  const auto action = request.at("action").get<std::string>();
  Json message = {{"source_request_id", id}};
  if (action == "continue")
    message["action"] = "checks.continue";
  else if (action == "file_ticket") {
    const auto sha = request.at("sha256").get<std::string>();
    if (!payload.at("sources").at("artifacts").contains(sha))
      throw std::invalid_argument(
          "Choose an input from this file copy assignment.");
    message["action"] = "checks.file-ticket";
    message["sha256"] = sha;
  } else
    throw std::invalid_argument(
        "Use continue or file_ticket for checked inputs.");
  return exchange_(origin, message);
}

Json TrainingControllerChecks::WorkerBudget(const std::string &node,
                                            int assignment_id,
                                            const Json &request) {
  ControllerStore store(database_);
  const auto assignment = store.LoadHostAssignment(assignment_id);
  if (!assignment || assignment->assignment_type != "model-training-run" ||
      assignment->node_name != node)
    throw std::out_of_range(
        "The local check assignment is unavailable for this worker.");
  if (request.at("action") == "activate" &&
      assignment->status != HostAssignmentStatus::Claimed)
    throw TrainingBudgetConflict(
        "Claim the target assignment before GPU activation.");
  const auto payload = Json::parse(assignment->desired_state_json);
  const auto config = payload.at("training_config");
  const auto origin = config.at("controller_budget_source").get<std::string>();
  const auto source_request =
      config.at("controller_source_request").get<std::string>();
  const auto peer = TrainingControllerLink(database_).Peer(origin);
  const auto prepared = Read(database_, origin, source_request, "receive");
  if (prepared.is_null() || prepared.at("assignment_id") != assignment_id ||
      prepared.at("job_id") != payload.at("job_id") ||
      config.at("gpu_lease_id") != request.at("lease_id"))
    throw std::invalid_argument(
        "The local worker check does not match its approved source.");
  if (request.at("action") == "activate")
    Runtime(store, peer, prepared.at("spec"));
  const auto result = exchange_(origin, {{"action", "checks.budget"},
                                         {"source_request_id", source_request},
                                         {"exchange", request}});
  const auto lease = result.at("lease");
  if (lease.at("id") != request.at("lease_id") ||
      lease.at("assignment_id") != assignment_id ||
      lease.at("node_name") != node ||
      lease.at("qualified_node_name") != OwnId(database_) + "/" + node ||
      lease.at("source_controller_fingerprint") != origin)
    throw std::runtime_error("The source allocation reply lost its controller "
                             "or assignment binding.");
  return result;
}

Json TrainingControllerChecks::Dispatch(const Json &spec) {
  std::lock_guard<std::recursive_mutex> control(TrainingService::Mutex());
  const auto target = spec.at("controller_fingerprint").get<std::string>();
  const auto peer = TrainingControllerLink(database_).Peer(target);
  ControllerStore store(database_);
  if (!SourceCurrent(store, spec))
    throw std::invalid_argument(
        "Select the current action and budget of a running source workflow.");
  if (!SendingAllowed(peer, spec))
    throw std::invalid_argument(
        "Select an approved target node, runtime and check limit.");
  const auto request = RequestId(spec);
  auto sent = Read(database_, target, request, "send");
  if (!sent.is_null() && sent.at("spec") != spec)
    throw std::invalid_argument(
        "The source check attempt already identifies different settings.");
  if (sent.is_null()) {
    sent = {{"spec", spec}, {"source_request_id", request}};
    Save(database_, target, request, "send", sent);
  }
  const Json message = {{"source_request_id", request}, {"spec", spec}};
  if (!sent.contains("prepared")) {
    auto packet = message;
    packet["action"] = "checks.prepare";
    const auto prepared = exchange_(target, packet);
    if (prepared.value("state", std::string{}) == "preparing_inputs" ||
        (prepared.value("state", std::string{}) == "failed" &&
         !prepared.contains("assignment_id"))) {
      if (prepared.at("controller_fingerprint") != target ||
          prepared.at("source_request_id") != request ||
          prepared.at("node_name") != spec.at("node_name") ||
          prepared.at("spec_sha256") != naim::ComputeSha256Hex(spec.dump()))
        throw std::runtime_error(
            "The target input preparation lost its request binding.");
      sent["copy_assignment_id"] = prepared.at("copy_assignment_id");
      Save(database_, target, request, "send", sent);
      return prepared;
    }
    if (prepared.at("controller_fingerprint") != target ||
        prepared.at("source_request_id") != request ||
        prepared.at("node_name") != spec.at("node_name") ||
        prepared.at("spec_sha256") != naim::ComputeSha256Hex(spec.dump()) ||
        prepared.at("job_id") != CheckJob(OwnId(database_), request) ||
        prepared.at("assignment_id").get<int>() <= 0)
      throw std::runtime_error("The target preparation lost its assignment or "
                               "immutable request binding.");
    sent["prepared"] = prepared;
    Save(database_, target, request, "send", sent);
  }
  const auto prepared = sent.at("prepared");
  TrainingBudgetLedger ledger(database_);
  const auto reservation_key = "controller-check/" + request;
  auto lease = ledger.FindReservation(reservation_key);
  if (!lease) {
    const auto remaining = ledger.AvailableForRun(
        spec.at("budget_id"), spec.at("run_id"), spec.at("run_limit_hours"));
    if (remaining < static_cast<std::int64_t>(spec.at("gpu_ids").size()) * 10000)
      throw TrainingBudgetConflict(
          "The shared experiment GPU budget has insufficient unreserved time.");
    lease = ledger.Reserve(
        spec.at("budget_id"), reservation_key, spec.at("run_id"),
        prepared.at("job_id"),
        target + "/" + prepared.at("node_name").get<std::string>(),
        spec.at("gpu_ids").size(),
        std::min(spec.at("maximum_gpu_ms").get<std::int64_t>(), remaining));
  }
  sent["lease_id"] = lease->at("id");
  Save(database_, target, request, "send", sent);
  const auto assignment = prepared.at("assignment_id").get<int>();
  if (lease->at("state") == "queued") {
    ledger.RenewQueued(lease->at("id"), assignment, lease->at("node_name"),
                       prepared.at("job_id"));
    auto commit = message;
    commit["action"] = "checks.commit";
    commit["lease"] = ledger.Lease(lease->at("id"));
    const auto result = exchange_(target, commit);
    if (result.at("controller_fingerprint") != target ||
        result.at("source_request_id") != request ||
        result.at("assignment_id") != assignment ||
        result.at("job_id") != prepared.at("job_id") ||
        result.at("spec_sha256") != naim::ComputeSha256Hex(spec.dump()))
      throw std::runtime_error(
          "The committed check lost its actual target assignment binding.");
    return result;
  }
  return Inspect(spec);
}

Json TrainingControllerChecks::Receive(const Json &peer, const Json &message) {
  const auto action = message.at("action").get<std::string>();
  if (action == "checks.prepare") {
    std::lock_guard<std::recursive_mutex> control(TrainingService::Mutex());
    return Prepare(peer, message);
  }
  if (action == "checks.commit") {
    std::lock_guard<std::recursive_mutex> control(TrainingService::Mutex());
    return Commit(peer, message);
  }
  if (action == "checks.inputs")
    return InputSources(peer, message);
  if (action == "checks.continue") {
    InputSources(peer, message);
    return {{"continue", true}};
  }
  if (action == "checks.file-ticket")
    return InputTicket(peer, message);
  if (action == "checks.stop") {
    std::lock_guard<std::recursive_mutex> control(TrainingService::Mutex());
    return Stop(peer, message);
  }
  if (action == "checks.status")
    return Status(peer, message);
  if (action == "checks.budget")
    return Budget(peer, message);
  throw std::invalid_argument(
      "Use a supported controller check exchange action.");
}
} // namespace naim::controller

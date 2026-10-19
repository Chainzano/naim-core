#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "training/training_budget.h"
#include "training/training_controller_checks.h"
#include "training/training_controller_link.h"
#include "training/training_executor_contract.h"

#include <filesystem>
#include <stdexcept>

int training_controller_checks_tests() {
  using namespace naim::controller;
  using Json = nlohmann::json;
  const auto check = [](bool value, const char *message) {
    if (!value)
      throw std::runtime_error(message);
  };
  const auto rejected = [&](auto action, const char *message) {
    bool refused = false;
    try {
      action();
    } catch (const std::exception &) {
      refused = true;
    }
    check(refused, message);
  };
  struct Temporary {
    std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("naim-controller-check-" +
         naim::ComputeSha256Hex(naim::RandomTokenBase64(12)));
    Temporary() { std::filesystem::create_directories(root); }
    ~Temporary() {
      std::error_code error;
      std::filesystem::remove_all(root, error);
    }
  } temporary;
  const auto source_path = (temporary.root / "source.sqlite").string();
  const auto target_path = (temporary.root / "target.sqlite").string();
  naim::ControllerStore source(source_path), target(target_path);
  source.Initialize();
  target.Initialize();
  const auto owner =
      source.CreateBootstrapAdmin("operator", "unused-fixture-password-hash");
  target.CreateBootstrapAdmin("operator", "unused-fixture-password-hash");
  naim::RegisteredHostRecord host;
  host.node_name = "target-node";
  host.registration_state = "registered";
  host.session_state = "connected";
  host.capabilities_json = Json{
      {"storage_root", (temporary.root / "target-storage").string()},
      {"runtime_capabilities",
       {{"training_executor", 1},
        {"training_budget", 1},
        {"training_artifact_files",
         1}}}}.dump();
  target.UpsertRegisteredHost(host);
  const auto image = "example.invalid/check@sha256:" + std::string(64, 'a');
  const Json operation = {
      {"id", "evaluate"},
      {"label", "Evaluate CUDA model"},
      {"description", "Return a bounded model quality report."},
      {"check_action", "evaluate"},
      {"entrypoint", Json::array({"python3", "/runtime/evaluate.py"})},
      {"inputs", Json::array()},
      {"outputs", Json::array({{{"key", "report"},
                                {"type", "report"},
                                {"label", "Result"},
                                {"description", "Measured model results."}}})},
      {"parameters",
       {{"type", "object"},
        {"properties", Json::object()},
        {"additionalProperties", false}}},
      {"resources",
       {{"gpu", true},
        {"min_gpu_memory_mb", 1},
        {"min_host_memory_mb", 1},
        {"min_disk_mb", 1}}}};
  const Json manifest = {{"schema_version", 1},
                         {"id", "check"},
                         {"version", "1"},
                         {"label", "CUDA model checks"},
                         {"description", "Immutable check-only CUDA runtime."},
                         {"image", image},
                         {"operations", Json::array({operation})}};
  ValidateTrainingExecutor(manifest);
  target.UpsertControllerSetting("training.executors.v1",
                                 Json::array({manifest}).dump());
  TrainingControllerLink source_link(source_path), target_link(target_path);
  const auto source_identity = source_link.PublicIdentity(),
             target_identity = target_link.PublicIdentity();
  const std::string source_id = source_identity.at("fingerprint"),
                    target_id = target_identity.at("fingerprint");
  const auto approval = [&](const Json &identity, bool receive) {
    return Json{{"identity", identity},
                {"name", "Other trusted controller"},
                {"endpoint", "https://example.invalid/naim"},
                {"policy",
                 {{"send_checks", !receive},
                  {"receive_checks", receive},
                  {"max_gpu_ms", 60000},
                  {"max_gpus", 1},
                  {"nodes", Json::array({host.node_name})},
                  {"runtimes", Json::array({{{"executor", "check"},
                                             {"operation", "evaluate"},
                                             {"image", image},
                                             {"platform", "linux/arm64"},
                                             {"action", "evaluate"}}})}}}};
  };
  source_link.Approve(approval(target_identity, false), "operator");
  target_link.Approve(approval(source_identity, true), "operator");
  TrainingControllerChecks *source_checks = nullptr, *target_checks = nullptr;
  const auto send = [&](bool to_target, const std::string &peer,
                        const Json &payload) {
    auto &sender = to_target ? source_link : target_link;
    auto &receiver = to_target ? target_link : source_link;
    const auto packet = sender.Seal(peer, payload);
    const auto opened = receiver.Open(packet);
    const auto reply = (to_target ? target_checks : source_checks)
                           ->Receive(opened.at("peer"), opened.at("payload"));
    return sender
        .Open(receiver.Seal(packet.at("from"), reply, opened.at("nonce")),
              packet.at("nonce"))
        .at("payload");
  };
  TrainingControllerChecks sending(
      source_path, (temporary.root / "source-artifacts").string(),
      [&](const auto &peer, const auto &payload) {
        return send(true, peer, payload);
      });
  TrainingControllerChecks receiving(
      target_path, (temporary.root / "target-artifacts").string(),
      [&](const auto &peer, const auto &payload) {
        return send(false, peer, payload);
      });
  std::filesystem::create_directory_symlink(temporary.root,
                                            temporary.root / "source-alias");
  TrainingControllerChecks alias(
      (temporary.root / "source-alias/source.sqlite").string(),
      (temporary.root / "source-artifacts").string());
  std::filesystem::create_symlink(source_path,
                                  temporary.root / "source-database-link");
  rejected(
      [&] {
        TrainingControllerChecks linked(
            (temporary.root / "source-database-link").string(), "");
      },
      "a controller check followed a symbolic link to a private database");
  source_checks = &sending;
  target_checks = &receiving;
  TrainingBudgetLedger ledger(source_path);
  const auto budget = ledger.CreateForRun("Remote check fixture", .1, owner.id,
                                          owner.id, "source-run");
  Json run = {{"id", "source-run"},
              {"control", "running"},
              {"experiment_budget_id", budget.at("id")},
              {"budget", {{"limit_hours", .1}}},
              {"stages", Json::array({{{"key", "check"},
                                       {"attempt", 0},
                                       {"manual_status", "pending"}}})}};
  source.UpsertModelTrainingRun({"source-run", run.dump()});
  const Json spec = {{"run_id", "source-run"},
                     {"stage_id", "check"},
                     {"attempt", 0},
                     {"controller_fingerprint", target_id},
                     {"node_name", host.node_name},
                     {"budget_id", budget.at("id")},
                     {"run_limit_hours", .1},
                     {"executor", "check"},
                     {"operation", "evaluate"},
                     {"check_action", "evaluate"},
                     {"image", image},
                     {"platform", "linux/arm64"},
                     {"gpu_ids", Json::array({"0"})},
                     {"maximum_gpu_ms", 60000},
                     {"name", "Remote CUDA check"},
                     {"parameters", Json::object()},
                     {"inputs", Json::object()}};
  const auto request =
      "check-" + naim::ComputeSha256Hex("source-run/check/0").substr(0, 48);
  const auto prepared = send(true, target_id,
                             {{"action", "checks.prepare"},
                              {"source_request_id", request},
                              {"spec", spec}});
  const auto assignment_id = prepared.at("assignment_id").get<int>();
  check(prepared.at("state") == "prepared" &&
            !target.ClaimNextHostAssignment(host.node_name),
        "a prepared remote check started without a source GPU allocation");
  check(target.LoadHostAssignment(assignment_id)->attempt_count == 0,
        "preparing a remote check consumed an execution attempt");
  // Simulate an interrupted preparation after the real job and assignment
  // committed, but before the controller check journal survived.
  {
    sqlite3 *raw = nullptr;
    check(sqlite3_open(target_path.c_str(), &raw) == SQLITE_OK,
          "the isolated target recovery fixture could not open");
    const int removed = sqlite3_exec(
        raw, "DELETE FROM training_controller_checks WHERE direction='receive'",
        nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    check(removed == SQLITE_OK,
          "the isolated preparation fault could not be injected");
  }
  const auto recovered = send(true, target_id,
                              {{"action", "checks.prepare"},
                               {"source_request_id", request},
                               {"spec", spec}});
  check(recovered.at("assignment_id") == assignment_id &&
            target.LoadModelTrainingJobs().size() == 1,
        "preparation recovery duplicated or replaced the actual target "
        "assignment");
  auto changed = spec;
  changed["maximum_gpu_ms"] = 30000;
  rejected(
      [&] {
        send(true, target_id,
             {{"action", "checks.prepare"},
              {"source_request_id", request},
              {"spec", changed}});
      },
      "a repeated request changed its immutable limits");
  const auto dispatched = sending.Dispatch(spec);
  check(dispatched.at("assignment_id") == assignment_id,
        "source budget binding changed the actual target assignment identity");
  const auto claimed = target.ClaimNextHostAssignment(host.node_name);
  check(claimed && claimed->id == assignment_id && claimed->attempt_count == 1,
        "the target check did not start exactly once after budget binding");
  const auto config =
      Json::parse(claimed->desired_state_json).at("training_config");
  const auto lease_id = config.at("gpu_lease_id");
  const auto active = receiving
                          .WorkerBudget(host.node_name, assignment_id,
                                        {{"action", "activate"},
                                         {"assignment_id", assignment_id},
                                         {"lease_id", lease_id}})
                          .at("lease");
  check(active.at("node_name") == host.node_name &&
            active.at("assignment_id") == assignment_id &&
            ledger.Lease(lease_id).at("node_name") ==
                target_id + "/" + host.node_name,
        "the source GPU lease lost its qualified controller and actual target "
        "assignment binding");
  rejected(
      [&] {
        receiving.WorkerBudget("unrelated-node", assignment_id,
                               {{"action", "activate"},
                                {"assignment_id", assignment_id},
                                {"lease_id", lease_id}});
      },
      "an unrelated worker activated the target check allocation");
  receiving.WorkerBudget(host.node_name, assignment_id,
                         {{"action", "observe"},
                          {"assignment_id", assignment_id},
                          {"lease_id", lease_id},
                          {"gpu_ms", 250}});
  const auto receipt = Json{{"action", "settle"},
                            {"assignment_id", assignment_id},
                            {"lease_id", lease_id},
                            {"gpu_ms", 500},
                            {"receipt_id", "actual-target-receipt"}};
  receiving.WorkerBudget(host.node_name, assignment_id, receipt);
  receiving.WorkerBudget(host.node_name, assignment_id, receipt);
  check(ledger.Read(budget.at("id")).at("used_gpu_ms") == 500 &&
            ledger.Read(budget.at("id")).at("reserved_gpu_ms") == 0,
        "remote settlement double charged or lost source budget use");
  target.UpdateHostAssignmentProgress(
      assignment_id,
      Json{{"report",
            {{"job_id", prepared.at("job_id")},
             {"assignment_id", assignment_id},
             {"status", "completed"},
             {"outputs", {{"report", {{"kind", "report"}, {"quality", .9}}}}}}}}
          .dump());
  target.TransitionClaimedHostAssignment(
      assignment_id, naim::HostAssignmentStatus::Applied, "fixture completed");
  const auto completed = sending.Dispatch(spec);
  check(completed.at("state") == "completed" &&
            completed.at("report").at("outputs").at("report").at("quality") ==
                .9,
        "a completed remote check lost its real worker receipt or measured "
        "result");
  auto next = spec;
  next["attempt"] = 1;
  run["stages"][0]["attempt"] = 1;
  source.UpsertModelTrainingRun({"source-run", run.dump()});
  const auto pending_stop = sending.Dispatch(next);
  run["control"] = "stopped";
  source.UpsertModelTrainingRun({"source-run", run.dump()});
  const auto cancelled = sending.Cancel(next);
  check(
      cancelled.at("state") == "stopped" && cancelled.at("unstarted") == true &&
          cancelled.at("assignment_id") == pending_stop.at("assignment_id") &&
          ledger.Read(budget.at("id")).at("reserved_gpu_ms") == 0,
      "an unclaimed target check did not return a bound zero-use stop receipt");

  next["attempt"] = 2;
  run["control"] = "running";
  run["stages"][0]["attempt"] = 2;
  source.UpsertModelTrainingRun({"source-run", run.dump()});
  const auto ready = sending.Dispatch(next);
  const auto second = target.ClaimNextHostAssignment(host.node_name);
  check(second && second->id == ready.at("assignment_id"),
        "the next check did not use its new actual assignment");
  const auto second_config =
      Json::parse(second->desired_state_json).at("training_config");
  const auto activation = Json{{"action", "activate"},
                               {"assignment_id", second->id},
                               {"lease_id", second_config.at("gpu_lease_id")}};
  auto restricted = approval(target_identity, false);
  restricted["policy"]["runtimes"][0]["image"] =
      "example.invalid/check@sha256:" + std::string(64, 'b');
  source_link.Approve(restricted, "operator");
  rejected(
      [&] { receiving.WorkerBudget(host.node_name, second->id, activation); },
      "a removed runtime permission still allowed GPU activation");
  source_link.Approve(approval(target_identity, false), "operator");
  run["control"] = "stopped";
  source.UpsertModelTrainingRun({"source-run", run.dump()});
  rejected(
      [&] { receiving.WorkerBudget(host.node_name, second->id, activation); },
      "a stopped source workflow still allowed target GPU activation");
  const auto stopping = sending.Cancel(next);
  const auto controls = target.LoadHostAssignments(
      host.node_name, std::nullopt,
      "training-control:" +
          second_config.value("job_id", ready.at("job_id").get<std::string>()));
  check(stopping.at("state") == "stopping" && controls.size() == 1 &&
            controls[0].assignment_type == "model-training-control" &&
            Json::parse(controls[0].desired_state_json).at("assignment_id") ==
                second->id,
        "stopping a claimed remote check did not address its actual local "
        "worker assignment");
  check(source.LoadRegisteredHost(host.node_name) == std::nullopt,
        "a remote check created a fake source-controller worker registration");
  return 0;
}

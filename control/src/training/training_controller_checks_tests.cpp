#include "naim/control/training/training_artifacts.h"
#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_controller_checks.h"
#include "naim/control/training/training_controller_link.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/control/training/training_placement.h"
#include "naim/control/training/training_service.h"
#include "naim/control/training/training_workflow_catalog.h"
#include "naim/runtime/runtime_status.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store.h"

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
      source.CreateBootstrapAdmin("operator");
  target.CreateBootstrapAdmin("operator");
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
  {
    const auto assignment_db = (temporary.root / "assignments.sqlite").string();
    naim::ControllerStore assignments(assignment_db);
    assignments.Initialize();
    assignments.UpsertRegisteredHost(host);
    naim::HostObservation observation;
    observation.node_name = host.node_name;
    const ControllerRequestSupport support;
    const TrainingService service(support, {});
    Json job = {{"node_name", host.node_name},
                {"base_model_path", "/models/base"},
                {"dataset_source", "/data/sample.jsonl"},
                {"output_root", "/runs/fixture"},
                {"training_config",
                 {{"gpu_ids", Json::array({"2"})},
                  {"training_gpu_backend", "cuda"}}}};
    const auto queue = [&](const std::string &id) {
      job["id"] = id;
      const auto created = service.CreateJob(
          TrainingCaller::Component("training.workflow"), assignment_db,
          temporary.root.string(), job);
      check(created.outcome == ServiceOutcome::Accepted,
            "The GPU assignment fixture could not create a job.");
      const auto queued = assignments.LoadHostAssignments(
          host.node_name, std::nullopt, "training:" + id);
      check(queued.size() == 1, "The training job lost its worker assignment.");
      return Json::parse(queued.front().desired_state_json);
    };
    naim::GpuTelemetrySnapshot gpu;
    gpu.source = "ROCm AMD SMI";
    observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu);
    assignments.UpsertHostObservation(observation);
    const auto amd = queue("amd-job");
    check(amd.at("training_gpu_backend") == "rocm" &&
              amd.at("training_config").at("gpu_ids") == Json::array({"2"}) &&
              !amd.at("training_config").contains("training_gpu_backend"),
          "The AMD assignment lost the selected device or trusted a job setting.");
    gpu.source = "vulkan-memory-budget";
    gpu.devices.emplace_back().gpu_device = "/dev/dri/renderD128";
    observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu);
    assignments.UpsertHostObservation(observation);
    job["training_config"]["gpu_ids"] = Json::array({"0"});
    const auto vulkan = queue("vulkan-job");
    check(vulkan.at("training_gpu_backend") == "rocm" &&
              vulkan.at("training_config").at("gpu_ids") == Json::array({"/dev/dri/renderD128"}),
          "The Vulkan assignment must bind the advertised render device.");
    job["training_config"]["gpu_ids"] = Json::array({"/dev/dri/renderD129"});
    check(!queue("other-job").contains("training_gpu_backend"),
          "An unreported render device was selected.");
    job["training_config"]["gpu_ids"] = Json::array({"2"});
    gpu.devices.clear();
    gpu.source = "nvml";
    observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu);
    assignments.UpsertHostObservation(observation);
    check(!queue("cuda-job").contains("training_gpu_backend"),
          "The NVIDIA assignment changed its default backend.");
    gpu.backend = "rocm";
    observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu);
    assignments.UpsertHostObservation(observation);
    job["method"] = "dataset_prepare";
    job["runner_profile"] = "speech-data";
    job["training_config"] = {{"gpu_ids", Json::array()}};
    check(!queue("cpu-job").contains("training_gpu_backend"),
          "CPU preparation inherited a GPU backend.");
  }
  {
    const auto path = (temporary.root / "lora.sqlite").string();
    naim::ControllerStore store(path);
    store.Initialize();
    auto primary = host;
    auto capabilities = Json::parse(primary.capabilities_json);
    capabilities["runtime_capabilities"]["training_lora_pair"] = 1;
    primary.capabilities_json = capabilities.dump();
    auto peer = primary;
    peer.node_name = "rocm-node";
    capabilities["storage_root"] = (temporary.root / "rocm-storage").string();
    peer.capabilities_json = capabilities.dump();
    store.UpsertRegisteredHost(primary);
    store.UpsertRegisteredHost(peer);
    naim::GpuTelemetrySnapshot gpu;
    gpu.source = "vulkan-memory-budget";
    gpu.devices.emplace_back().gpu_device = "/dev/dri/renderD128";
    naim::HostObservation observation;
    observation.node_name = peer.node_name;
    observation.gpu_telemetry_json = naim::SerializeGpuTelemetryJson(gpu);
    store.UpsertHostObservation(observation);

    const ControllerRequestSupport support;
    const TrainingService service(support, {});
    const auto caller = TrainingCaller::Component("training.workflow");
    Json request = {{"id", "lora-pair"}, {"node_name", primary.node_name},
                    {"base_model_path", "/models/base"},
                    {"dataset_source", "/data/train.jsonl"},
                    {"output_root", "/runs/lora-pair"},
                    {"training_config",
                     {{"gpu_ids", Json::array({"GPU-a"})},
                      {"lora_peer_node", primary.node_name},
                      {"training_image", "local-cuda"},
                      {"dataset_artifact", {{"version", "test"}}}}}};
    check(service.CreateJob(caller, path, temporary.root.string(), request).outcome ==
              ServiceOutcome::Unprocessable,
          "a LoRA pair accepted the same worker twice");
    request["training_config"]["lora_peer_node"] = peer.node_name;
    Json graph = {
        {"nodes", Json::array({
            {{"id", "base"}, {"type", "model"},
             {"settings", {{"model_path", "/models/base"}}}},
            {{"id", "data"}, {"type", "dataset"},
             {"settings", {{"job_id", "checked-data"}}}},
            {{"id", "train"}, {"type", "train"},
             {"settings", {{"node_name", primary.node_name},
                           {"gpu_ids", Json::array({"GPU-a"})},
                           {"lora_peer_node", peer.node_name},
                           {"max_minutes", 30}}}}
        })},
        {"edges", Json::array({
            {{"source", "base"}, {"target", "train"}, {"targetHandle", "model"}},
            {{"source", "data"}, {"target", "train"}, {"targetHandle", "dataset"}}
        })}
    };
    check(ValidateTrainingWorkflow(graph).at("ok").get<bool>(),
          "the graph rejected a valid paired LoRA placement");
    const auto estimate = TrainingWorkflowEstimate(graph, Json::array(), 1);
    check(estimate.at("gpu_hour_cap") == 1 &&
              estimate.at("serial_duration_cap_minutes") == 30 &&
              estimate.at("actions").back().at("lora_peer_node") == peer.node_name,
          "the graph estimate lost the second LoRA GPU");
    graph["nodes"][2]["settings"]["lora_peer_node"] = "";
    check(ValidateTrainingWorkflow(graph).at("ok").get<bool>(),
          "the optional second worker broke single-node LoRA");
    graph["nodes"][2]["settings"]["lora_peer_node"] = primary.node_name;
    check(!ValidateTrainingWorkflow(graph).at("ok").get<bool>(),
          "the graph accepted a duplicate LoRA worker");
    const auto created = service.CreateJob(caller, path, temporary.root.string(), request);
    check(created.outcome == ServiceOutcome::Accepted,
          "the controller could not create a paired LoRA job");
    const auto assignments =
        store.LoadHostAssignments(std::nullopt, std::nullopt, "training:lora-pair");
    check(assignments.size() == 2 &&
              assignments[0].node_name == primary.node_name &&
              assignments[1].node_name == peer.node_name,
          "a paired LoRA job did not dispatch to both selected nodes");
    const auto first = Json::parse(assignments[0].desired_state_json);
    const auto second = Json::parse(assignments[1].desired_state_json);
    check(first.at("lora_group").at("id") == second.at("lora_group").at("id") &&
              first.at("lora_group").at("rank") == 0 &&
              second.at("lora_group").at("rank") == 1 &&
              second.at("job_id") == first.at("job_id") &&
              second.at("dataset_source") == first.at("dataset_source") &&
              second.at("output_root") != first.at("output_root") &&
              second.at("training_gpu_backend") == "rocm" &&
              second.at("training_config").at("gpu_ids") ==
                  Json::array({"/dev/dri/renderD128"}) &&
              !second.at("training_config").contains("training_image") &&
              !second.at("training_config").contains("dataset_artifact") &&
              !second.contains("controller_workflow_inputs"),
          "one worker inherited the other worker's runtime policy or paths");
    store.UpdateHostAssignmentStatus(assignments[0].id,
                                     naim::HostAssignmentStatus::Applied, "done");
    const auto read = [&] {
      return service.GetJob(caller, path, "lora-pair", false).payload.at("job");
    };
    check(read().at("status") == "queued" && read().at("lora_nodes").size() == 2,
          "primary completion hid a peer that was still active");
    store.UpdateHostAssignmentStatus(assignments[1].id,
                                     naim::HostAssignmentStatus::Applied, "done");
    check(read().at("status") == "completed",
          "terminal paired assignments did not complete the job");
    request["id"] = "lora-stop";
    check(service.CreateJob(caller, path, temporary.root.string(), request).outcome ==
              ServiceOutcome::Accepted &&
              service.UpdateJobStatus(caller, path, "lora-stop", "stopping",
                                      "stopping").outcome == ServiceOutcome::Ok,
          "the paired LoRA stop request failed");
    const auto controls =
        store.LoadHostAssignments(std::nullopt, std::nullopt, "training-control:lora-stop");
    check(controls.size() == 2 && controls[0].node_name != controls[1].node_name,
          "the stop request did not reach both LoRA workers");
  }
  {
    const auto path = (temporary.root / "group.sqlite").string();
    naim::ControllerStore store(path);
    store.Initialize();
    auto member = host;
    auto capabilities = Json::parse(member.capabilities_json);
    capabilities["runtime_capabilities"]["training_groups"] = 1;
    capabilities["runtime_capabilities"]["training_groups_tls"] = 1;
    member.capabilities_json = capabilities.dump();
    for (const auto *node : {"group-a", "group-b", "group-c"}) {
      member.node_name = node;
      store.UpsertRegisteredHost(member);
    }
    const ControllerRequestSupport support;
    const TrainingService service(support, {});
    const auto caller = TrainingCaller::Component("training.workflow");
    const Json placement = {
        {"mode", "joint"},
        {"workers", Json::array({
            {{"node_name", "group-a"}, {"gpu_ids", Json::array({"0", "1"})}},
            {{"node_name", "group-b"}, {"gpu_ids", Json::array({"0"})}},
            {{"node_name", "group-c"}, {"gpu_ids", Json::array({"0"})}}
        })}
    };
    Json request = {
        {"id", "three-workers"}, {"method", "sft_lora"},
        {"base_model_path", "/models/base"}, {"dataset_source", "/data/train.jsonl"},
        {"output_root", "/runs/three-workers"},
        {"training_config", {{"training_placement", placement}, {"max_runtime_seconds", 15}}}
    };
    request["training_config"]["lora_peer_node"] = "group-b";
    check(service.CreateJob(caller, path, temporary.root.string(), request).outcome ==
              ServiceOutcome::Unprocessable,
          "the controller combined two incompatible group placement contracts");
    request["training_config"].erase("lora_peer_node");
    request["method"] = "sft_evaluate";
    check(service.CreateJob(caller, path, temporary.root.string(), request).outcome ==
              ServiceOutcome::Unprocessable,
          "a group accepted a non-training method");
    request["method"] = "sft_lora";
    const auto created = service.CreateJob(caller, path, temporary.root.string(), request);
    check(created.outcome == ServiceOutcome::Accepted &&
              created.payload.at("job").at("node_name") == "group-a",
          "the controller could not create a four-GPU training group");
    const auto assignments =
        store.LoadHostAssignments(std::nullopt, std::nullopt, "training:three-workers");
    check(assignments.size() == 3, "the group lost an assignment");
    TrainingBudgetLedger ledger(path);
    int offset = 0;
    for (std::size_t index = 0; index < assignments.size(); ++index) {
      const auto payload = Json::parse(assignments[index].desired_state_json);
      const auto &group = payload.at("training_group");
      const auto &config = payload.at("training_config");
      const auto lease = ledger.Lease(config.at("gpu_lease_id"));
      check(group.at("world_size") == 4 && group.at("node_index") == index &&
                group.at("rank_offset") == offset &&
                group.at("workers") == placement.at("workers") &&
                lease.at("node_name") == assignments[index].node_name &&
                lease.at("gpu_count") == config.at("gpu_ids").size(),
            "a member lost its training rank offset or GPU lease");
      offset += static_cast<int>(config.at("gpu_ids").size());
    }
    store.UpdateHostAssignmentStatus(assignments[0].id,
                                     naim::HostAssignmentStatus::Applied, "done");
    const auto read = [&] {
      return service.GetJob(caller, path, "three-workers", false).payload.at("job");
    };
    check(read().at("status") == "queued" && read().at("training_workers").size() == 3,
          "one worker was allowed to complete the group");
    check(service.UpdateJobStatus(caller, path, "three-workers", "stopping",
                                 "stopping").outcome == ServiceOutcome::Ok,
          "group stop was refused");
    const auto commands = store.LoadHostAssignments(
        std::nullopt, std::nullopt, "training-control:three-workers");
    check(commands.size() == 3, "a group stop skipped a worker");
    for (std::size_t index = 0; index < assignments.size(); ++index) {
      store.UpdateHostAssignmentStatus(assignments[index].id,
                                       naim::HostAssignmentStatus::Claimed, "finishing");
      const auto step = [](int number, bool resumable) {
        return Json{{"path", "checkpoint-" + std::to_string(number)},
                    {"resumable", resumable}};
      };
      check(store.UpdateHostAssignmentProgress(
                assignments[index].id,
                Json{{"report", {{"status", "stopped"}, {"checkpoints", Json::array({
                    step(3, true), step(12, index != 2), step(24 + static_cast<int>(index), true)
                })}}}}.dump()),
            "the checkpoint report was not saved");
      store.UpdateHostAssignmentStatus(assignments[index].id,
                                       naim::HostAssignmentStatus::Applied, "stopped");
    }
    check(read().at("status") == "stopped", "the group did not acknowledge a stop");
    const auto saved = *store.LoadModelTrainingJob("three-workers");
    auto selection = *ReadTrainingPlacement(Json::parse(saved.training_config_json));
    const auto common = SelectTrainingGroupCheckpoint(store, saved, selection);
    check(common && common->joint_step == 3,
          "joint recovery did not choose the latest resumable common step");
    selection.mode = "independent";
    const auto separate = SelectTrainingGroupCheckpoint(store, saved, selection);
    check(separate && !separate->joint_step,
          "independent recovery forced all workers to use one checkpoint step");
  }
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
  naim::FileTransferTicketRecord controller_ticket;
  controller_ticket.ticket_id = "controller-requester-fixture";
  controller_ticket.source_node_name = "storage-fixture";
  controller_ticket.requester_controller_fingerprint = target_id;
  controller_ticket.source_paths_json =
      "[\"/storage/training/artifacts/manifests/checked.json\"]";
  controller_ticket.expires_at = "2099-01-01 00:00:00";
  controller_ticket.max_chunk_bytes = 4 * 1024 * 1024;
  source.InsertFileTransferTicket(controller_ticket);
  const auto stored_ticket =
      source.LoadFileTransferTicket(controller_ticket.ticket_id);
  check(stored_ticket && stored_ticket->requester_node_name.empty() &&
            stored_ticket->requester_controller_fingerprint == target_id,
        "a controller file grant lost its explicit non-worker principal");
  auto invalid_ticket = controller_ticket;
  invalid_ticket.requester_node_name = "unrelated-worker";
  rejected([&] { source.InsertFileTransferTicket(invalid_ticket); },
           "a file grant accepted two different requester principals");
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
  bool interrupt_prepare = true;
  TrainingControllerChecks sending(
      source_path, (temporary.root / "source-artifacts").string(),
      [&](const auto &peer, const auto &payload) {
        if (interrupt_prepare && payload.at("action") == "checks.prepare")
          throw std::runtime_error(
              "Fixture interrupts the first prepare exchange.");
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
  rejected([&] { sending.Dispatch(spec); },
           "The private fixture did not interrupt initial preparation.");
  interrupt_prepare = false;
  const auto prepared = send(true, target_id,
                             {{"action", "checks.prepare"},
                              {"source_request_id", request},
                              {"spec", spec}});
  const auto assignment_id = prepared.at("assignment_id").get<int>();
  ControllerRequestSupport request_support;
  TrainingService service(request_support, {});
  check(
      service
              .UpdateJobStatus(TrainingCaller::Request(AuthCredentials{}), target_path,
                               prepared.at("job_id").get<std::string>(), "queued", "queued")
              .outcome == ServiceOutcome::Conflict,
      "A direct job request bypassed the source graph's held check controls.");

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
  const auto previous = ledger.Reserve(budget.at("id"), "previous-check",
                                       "other-run", "other-check", "other-node",
                                       1, 330001);
  ledger.Activate(previous.at("id"), 800, "other-node");
  ledger.Settle(previous.at("id"), 800, 330001, "previous-check-final");
  const auto dispatched = sending.Dispatch(spec);
  check(dispatched.at("assignment_id") == assignment_id,
        "source budget binding changed the actual target assignment identity");
  const auto claimed = target.ClaimNextHostAssignment(host.node_name);
  check(claimed && claimed->id == assignment_id && claimed->attempt_count == 1,
        "the target check did not start exactly once after budget binding");
  const auto config =
      Json::parse(claimed->desired_state_json).at("training_config");
  const auto lease_id = config.at("gpu_lease_id");
  check(ledger.Lease(lease_id).at("maximum_gpu_ms") == 29999,
        "a remote check ignored cost already charged by another shared run");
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
  check(ledger.Read(budget.at("id")).at("used_gpu_ms") == 330501 &&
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
  // These private metadata fixtures test grants, not model quality or CUDA.
  ledger.ReleaseUnstarted(second_config.at("gpu_lease_id"), second->id,
                          target_id + "/" + host.node_name,
                          "fixture-never-allocated");
  naim::RegisteredHostRecord storage;
  storage.node_name = "storage-fixture";
  storage.registration_state = "registered";
  storage.session_state = "connected";
  storage.storage_role_enabled = true;
  storage.capabilities_json =
      Json{{"storage_root", (temporary.root / "source-storage").string()}}
          .dump();
  source.UpsertRegisteredHost(storage);
  auto file_approval = approval(target_identity, false);
  file_approval["policy"]["file_sources"] =
      Json::array({{{"node_name", storage.node_name},
                    {"endpoint", "http://127.0.0.1:29999"}}});
  source_link.Approve(file_approval, "operator");
  const std::string artifact_sha(64, 'd'), manifest_sha(64, 'e');
  const Json metadata = {{"artifact_contract_version", 2},
                         {"sha256", artifact_sha},
                         {"manifest_sha256", manifest_sha},
                         {"kind", "dataset"},
                         {"format", "fixture-v2"},
                         {"payload_kind", "directory"},
                         {"size_bytes", 32},
                         {"file_count", 1},
                         {"dependencies", Json::array()}};
  const Json publication = {
      {"type", "files-v2"},
      {"status", "verified"},
      {"node_name", storage.node_name},
      {"payload_kind", "directory"},
      {"manifest_sha256", manifest_sha},
      {"payload_relative_path",
       "training/artifacts/v2/" + artifact_sha + "/payload"},
      {"manifest_relative_path",
       "training/artifacts/manifests/" + manifest_sha + ".json"}};
  const Json replica = {
      {"node_name", storage.node_name},
      {"manifest_sha256", manifest_sha},
      {"path", (temporary.root / "source-storage" / "payload").string()},
      {"storage_publication", publication}};
  TrainingArtifacts versions(source);
  sqlite3 *raw = nullptr;
  check(sqlite3_open(source_path.c_str(), &raw) == SQLITE_OK,
        "The private file fixture could not open.");
  {
    naim::SqliteStatement version(
        raw,
        "INSERT INTO training_artifact_versions VALUES(?1,'fixture',?2,1)");
    version.BindText(1, artifact_sha);
    version.BindText(2, metadata.dump());
    version.StepDone();
    naim::SqliteStatement copy(raw, "INSERT INTO training_artifact_replicas "
                                    "VALUES('fixture',?1,?2,?3,1,'ready')");
    copy.BindText(1, artifact_sha);
    copy.BindText(2, storage.node_name);
    copy.BindText(3, replica.dump());
    copy.StepDone();
  }
  sqlite3_close(raw);
  next["attempt"] = 3;
  next["inputs"]["dataset"] = metadata;
  run["control"] = "running";
  run["stages"][0]["attempt"] = 3;
  source.UpsertModelTrainingRun({"source-run", run.dump()});
  const auto copying = sending.Dispatch(next);
  check(copying.at("state") == "preparing_inputs" &&
            !copying.contains("assignment_id") &&
            ledger.Read(budget.at("id")).at("reserved_gpu_ms") == 0,
        "A foreign input created GPU work before its checked local copy "
        "existed.");
  const auto file_request =
      "check-" + naim::ComputeSha256Hex("source-run/check/3").substr(0, 48);
  const Json grant_request = {{"action", "checks.file-ticket"},
                              {"source_request_id", file_request},
                              {"sha256", artifact_sha}};
  const auto granted = send(false, source_id, grant_request);
  const auto ticket = source.LoadFileTransferTicket(granted.at("ticket_id"));
  check(ticket && ticket->requester_node_name.empty() &&
            ticket->requester_controller_fingerprint == target_id &&
            Json::parse(ticket->source_paths_json).size() == 2 &&
            granted.at("artifact").at("sha256") == artifact_sha &&
            ledger.Read(budget.at("id")).at("reserved_gpu_ms") == 0,
        "A controller file grant lost its principal or allocated GPU time.");
  auto other_grant = grant_request;
  other_grant["sha256"] = std::string(64, 'f');
  rejected([&] { send(false, source_id, other_grant); },
           "A controller obtained a file grant outside the selected inputs.");
  const auto control = target.ClaimNextHostAssignment(host.node_name);
  check(control && control->assignment_type == "model-training-control",
        "The original claimed fixture stop control was lost.");
  target.TransitionClaimedHostAssignment(
      control->id, naim::HostAssignmentStatus::Applied,
      "Private fixture control acknowledged");
  const auto copy_assignment = target.ClaimNextHostAssignment(host.node_name);
  check(copy_assignment &&
            copy_assignment->id == copying.at("copy_assignment_id") &&
            copy_assignment->assignment_type == "controller-check-inputs",
        "The checked file copy did not use its own actual I/O assignment.");
  const Json copy_request = {{"assignment_id", copy_assignment->id},
                             {"action", "file_ticket"},
                             {"sha256", artifact_sha}};
  rejected(
      [&] {
        receiving.WorkerInputs("unrelated-node", copy_assignment->id,
                               copy_request);
      },
      "An unrelated worker obtained another node's controller input grant.");
  const auto worker_grant =
      receiving.WorkerInputs(host.node_name, copy_assignment->id, copy_request);
  check(worker_grant.at("artifact") == granted.at("artifact"),
        "The input worker did not retain its source content identity.");
  const auto copy_payload = Json::parse(copy_assignment->desired_state_json);
  const auto copy_root =
      std::filesystem::path(copy_payload.at("output_root").get<std::string>()) /
      "inputs" / artifact_sha;
  const Json checked_copy = {
      {"path", (copy_root / "payload").string()},
      {"path_kind", "directory"},
      {"node_name", host.node_name},
      {"manifest_path", (copy_root / "checked-manifest.json").string()},
      {"manifest_sha256", manifest_sha}};
  // Simulate a worker receipt only in the isolated protocol fixture.
  target.UpdateHostAssignmentProgress(
      copy_assignment->id,
      Json{{"controller_inputs",
            {{"assignment_id", copy_assignment->id},
             {"source_controller", source_id},
             {"spec_sha256", copy_payload.at("spec_sha256")},
             {"copies", {{artifact_sha, checked_copy}}}}}}
          .dump());
  target.TransitionClaimedHostAssignment(copy_assignment->id,
                                         naim::HostAssignmentStatus::Applied,
                                         "Private fixture input receipt");
  const auto imported = sending.Dispatch(next);
  check(imported.contains("assignment_id") &&
            imported.at("state") == "queued" &&
            TrainingArtifacts(target)
                    .Resolve(artifact_sha, host.node_name, true)
                    .at("path") == checked_copy.at("path") &&
            !target.LoadRegisteredHost(storage.node_name),
        "Checked input registration required a fake foreign storage node or "
        "lost its local path.");
  Json cached_capabilities = {
      {"nodes", Json::array({{{"node_name", host.node_name},
                              {"session_state", "connected"}}})},
      {"runtimes",
       Json::array({{{"runtime", file_approval.at("policy").at("runtimes")[0]},
                     {"operation", operation},
                     {"executor", manifest}}})},
      {"max_gpu_ms", 60000},
      {"max_gpus", 1}};
  source.UpsertControllerSetting("training.controller-capabilities." +
                                     target_id,
                                 cached_capabilities.dump());
  const auto graph_executors = TrainingGraphExecutors(source);
  check(graph_executors.size() == 1 &&
            graph_executors[0].at("controller_check").at("fingerprint") ==
                target_id &&
            graph_executors[0].at("operations").size() == 1 &&
            TrainingExecutorBlocks(graph_executors)[0].at("label") ==
                operation.at("label").get<std::string>() +
                    " · " + file_approval.at("name").get<std::string>() &&
            TrainingExecutorBlocks(graph_executors)[0]
                    .at("controller_check")
                    .at("nodes")[0]
                    .at("node_name") == host.node_name,
        "The graph catalogue lost the approved remote check's separate "
        "controller identity.");
  run["control"] = "stopped";
  source.UpsertModelTrainingRun({"source-run", run.dump()});
  rejected([&] { send(false, source_id, grant_request); },
           "A stopped run still issued new controller file grants.");
  const auto imported_stop = sending.Cancel(next);
  check(
      imported_stop.at("state") == "stopped" &&
          ledger.Read(budget.at("id")).at("reserved_gpu_ms") == 0,
      "Stopping a copied but unclaimed check kept an unused GPU reservation.");
  check(source.LoadRegisteredHost(host.node_name) == std::nullopt,
        "a remote check created a fake source-controller worker registration");
  return 0;
}

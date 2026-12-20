#include <array>
#include <barrier>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/control/bundle/bundle_cli_service.h"
#include "naim/control/infra/controller_print_service.h"
#include "naim/control/infra/controller_runtime_support_service.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/knowledge/knowledge_vault_service_repository.h"
#include "naim/control/plane/desired_state_policy_service.h"
#include "naim/control/plane/plane_realization_service.h"

#include "naim/importing/import_bundle.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/plane_generation_conflict.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace fs = std::filesystem;

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::DesiredState BuildRenderedState(int max_num_seqs, bool enable_knowledge_skills = false) {
  json desired_state_v2{
                        {"version", 2},
                        {"plane_name", "apply-runtime-overrides"},
                        {"plane_mode", "llm"},
                        {"model",
                         {
                          {"source", {{"type", "local"}, {"path", "/models/qwen"}}},
                          {"materialization", {{"mode", "reference"}, {"local_path", "/models/qwen"}}},
                          {"served_model_name", "qwen-apply-runtime-overrides"},
                          }},
                        {"runtime",
                         {
                          {"engine", "llama.cpp"},
                          {"workers", 1},
                          {"max_model_len", 4096},
                          {"llama_ctx_size", 4096},
                          {"max_num_seqs", max_num_seqs},
                          {"gpu_memory_utilization", 0.9},
                          }},
                        {"placement", {{"execution_node", "gpu-hostd"}}},
                        {"infer", {{"replicas", 1}}},
                        {"worker", {{"gpu_device", "0"}}},
                        {"app", {{"enabled", false}}},
                        };
  if (enable_knowledge_skills) {
    desired_state_v2["skills"] = {
                                  {"enabled", true},
                                  {"factory_skill_ids", json::array({"existing-skill"})},
                                  };
    desired_state_v2["knowledge"] = {
                                     {"enabled", true},
                                     };
  }
  naim::DesiredStateV2Validator::ValidateOrThrow(desired_state_v2);
  auto state = naim::DesiredStateV2Renderer::Render(desired_state_v2);
  // The controller adds the observed GPU inventory of the host before it
  // schedules; this test has no host observation.
  state.nodes.front().gpu_memory_mb["0"] = 24576;
  return state;
}

// The plane runs on placement.execution_node gpu-hostd, so the host must be a
// connected worker. It also keeps model storage.
void RegisterGpuHost(const std::string& db_path, const fs::path& storage_root) {
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "gpu-hostd";
  host.registration_state = "registered";
  host.onboarding_state = "completed";
  host.session_state = "connected";
  host.transport_mode = "out";
  host.execution_mode = "mixed";
  host.derived_role = "compute";
  host.storage_role_enabled = true;
  host.session_expires_at =
      naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(600);
  host.last_heartbeat_at =
      naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  host.capabilities_json = json{{"storage_root", storage_root.string()}}.dump();
  store.UpsertRegisteredHost(host);
}

// Two actions at the same time: each answer has the text of its own action only.
void TestActionsAtTheSameTime(const naim::controller::BundleCliService& service,
                              const fs::path& folder, const json& content) {
  struct Request {
    std::string bundle;
    std::string expected;
    int wrong = 0;
  };
  std::array<Request, 2> requests;
  for (std::size_t index = 0; index < requests.size(); ++index) {
    const auto bundle = folder / ("bundle-" + std::to_string(index));
    fs::create_directories(bundle);
    auto plane = content;
    plane["plane_name"] = "request-" + std::to_string(index);
    std::ofstream(bundle / "desired-state.v2.json") << plane.dump();
    requests[index].bundle = bundle.string();
    requests[index].expected =
        service.ExecutePreviewBundleAction(bundle.string(), std::nullopt).output;
    Expect(requests[index].expected.contains("plane=request-" + std::to_string(index)),
           "the answer has the text of the action");
  }
  std::barrier start(static_cast<std::ptrdiff_t>(requests.size()));
  const auto repeat = [&](Request& request) {
    for (int round = 0; round < 100; ++round) {
      start.arrive_and_wait();
      const auto result = service.ExecutePreviewBundleAction(request.bundle, std::nullopt);
      request.wrong += result.output == request.expected ? 0 : 1;
    }
  };
  {
    std::jthread other([&]() { repeat(requests[1]); });
    repeat(requests[0]);
  }
  Expect(requests[0].wrong == 0 && requests[1].wrong == 0,
         "two actions at the same time mixed " + std::to_string(requests[0].wrong) + " and " +
             std::to_string(requests[1].wrong) + " answers");
}

}  // namespace

int bundle_cli_service_tests() {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path temp_root =
    fs::temp_directory_path() / ("naim-bundle-cli-service-tests-" + std::to_string(suffix));
  const fs::path db_path = temp_root / "controller.sqlite";
  const fs::path artifacts_root = temp_root / "artifacts";
  std::error_code error;
  fs::remove_all(temp_root, error);
  fs::create_directories(artifacts_root);

  naim::controller::ControllerRuntimeSupportService runtime_support;
  naim::controller::ControllerPrintService print_service(runtime_support);
  naim::controller::DesiredStatePolicyService desired_state_policy_service;
  naim::controller::PlaneRealizationService plane_realization_service(
    &runtime_support,
    300,
    naim::test::kDefaultSettings.control.compose);
  naim::controller::BundleCliService bundle_cli_service(
    print_service,
    desired_state_policy_service,
    plane_realization_service,
    naim::test::kDefaultSettings.control,
    runtime_support,
    artifacts_root.string(),
    300);

  RegisterGpuHost(db_path.string(), temp_root);
  {
    naim::ControllerStore store(db_path.string());
    bundle_cli_service.CheckDesiredState(
        db_path.string(), BuildRenderedState(16, true), artifacts_root.string());
    Expect(store.LoadPlanes().empty(), "a check does not save the plane");
    Expect(!store.LoadSkillsFactorySkill("knowledge-vault-replica-search").has_value(),
           "a check does not save the common Skills");
    Expect(store.LoadHostAssignments(std::nullopt, std::nullopt, std::nullopt).empty(),
           "a check gives no work to a node");
    const auto reason_of = [](const auto& action) {
      try {
        action();
      } catch (const std::exception& error) {
        return std::string(error.what());
      }
      return std::string();
    };
    auto without_gpu = BuildRenderedState(16);
    for (auto& node : without_gpu.nodes) {
      node.gpu_memory_mb.clear();
    }
    auto without_disk = BuildRenderedState(16);
    without_disk.disks.clear();
    for (const auto& refused : {without_gpu, without_disk}) {
      const auto reason = reason_of([&]() {
        bundle_cli_service.CheckDesiredState(db_path.string(), refused, artifacts_root.string());
      });
      const auto save_reason = reason_of([&]() {
        (void)bundle_cli_service.ApplyDesiredState(
            std::cout, db_path.string(), refused, artifacts_root.string(), "test-refused");
      });
      Expect(!reason.empty() && reason == save_reason,
             "a check gives the reason of the save: '" + reason + "', '" + save_reason + "'");
    }
    Expect(store.LoadPlanes().empty(), "a refused save does not store the plane");
  }
  Expect(
    bundle_cli_service.ApplyDesiredState(
      std::cout,
      db_path.string(),
      BuildRenderedState(16),
      artifacts_root.string(),
      "test-state-16") == 0,
    "first apply should succeed");
  Expect(
    bundle_cli_service.ApplyDesiredState(
      std::cout,
      db_path.string(),
      BuildRenderedState(24),
      artifacts_root.string(),
      "test-state-24") == 0,
    "second apply should succeed");

  naim::ControllerStore store(db_path.string());
  store.Initialize();
  const auto stored_state = store.LoadDesiredState("apply-runtime-overrides");
  Expect(stored_state.has_value(), "stored desired state should exist");
  Expect(
    stored_state->inference.max_num_seqs == 24,
    "stored desired state should preserve updated max_num_seqs");
  Expect(
    stored_state->inference.llama_ctx_size == 4096,
    "stored desired state should preserve updated llama_ctx_size");
  Expect(
    stored_state->inference.max_model_len == 4096,
    "stored desired state should preserve updated max_model_len");
  Expect(
    std::abs(stored_state->inference.gpu_memory_utilization - 0.9) < 1e-9,
    "stored desired state should preserve updated gpu_memory_utilization");

  {
    const auto save = [&](int expected) {
      return bundle_cli_service.ApplyDesiredState(
          std::cout, db_path.string(), BuildRenderedState(24), artifacts_root.string(),
          "test-generation", true, expected);
    };
    const int current = *store.LoadDesiredGeneration("apply-runtime-overrides");
    try {
      (void)save(current - 1);
      throw std::logic_error("a save with an old generation must be refused");
    } catch (const naim::PlaneGenerationConflict& conflict) {
      Expect(conflict.Current() == current, "the conflict has the current generation");
    }
    Expect(*store.LoadDesiredGeneration("apply-runtime-overrides") == current,
           "a refused save keeps the generation");
    Expect(save(current) == 0 &&
               *store.LoadDesiredGeneration("apply-runtime-overrides") == current + 1,
           "a save with the current generation succeeds");
  }

  const auto serialized_v2 =
    nlohmann::json::parse(naim::SerializeDesiredStateV2Json(*stored_state));
  Expect(
    serialized_v2.at("runtime").at("max_num_seqs").get<int>() == 24,
    "projected desired-state.v2 should preserve updated max_num_seqs");

  Expect(
    bundle_cli_service.ApplyDesiredState(
      std::cout,
      db_path.string(),
      BuildRenderedState(32, true),
      artifacts_root.string(),
      "test-knowledge-skills") == 0,
    "knowledge skills apply should succeed");
  const auto knowledge_state = store.LoadDesiredState("apply-runtime-overrides");
  Expect(knowledge_state.has_value(), "knowledge desired state should exist");
  Expect(
    knowledge_state->skills.has_value() &&
      knowledge_state->skills->factory_skill_ids ==
        std::vector<std::string>({
          "existing-skill",
          "knowledge-vault-replica-search",
          "knowledge-vault-replica-answer-with-citations",
          "knowledge-vault-replica-gap-check",
        }),
    "Knowledge Vault common skills should auto-attach during apply");
  Expect(
    store.LoadSkillsFactorySkill("knowledge-vault-replica-search").has_value(),
    "Knowledge Vault common skill should be seeded during apply");

  {
    const auto managed_db = (temp_root / "managed.sqlite").string();
    const auto managed_artifacts = (temp_root / "managed-artifacts").string();
    RegisterGpuHost(managed_db, temp_root);
    naim::ControllerStore managed_store(managed_db);
    managed_store.Initialize();

    Expect(bundle_cli_service.ApplyDesiredState(
               std::cout, managed_db, BuildRenderedState(16, true), managed_artifacts,
               "managed-rollout-test", false) == 0,
           "managed rollout should stage without a running hostd");
    const auto plane = managed_store.LoadPlane("apply-runtime-overrides");
    Expect(plane.has_value() && plane->generation == 1 &&
               plane->applied_generation == 0 && plane->state == "stopped",
           "managed rollout should retain unapplied lifecycle state");
    Expect(managed_store
               .LoadHostAssignments(std::nullopt, std::nullopt, std::nullopt)
               .empty(),
           "staging must not enqueue runtime probes or service creation");
    Expect(!naim::controller::KnowledgeVaultServiceRepository{}
                .LoadService(managed_db, "kv_default")
                .has_value(),
           "staging must leave Knowledge Vault admission to start-plane");
    Expect(!fs::exists(managed_artifacts),
           "managed staging must not materialize runtime artifacts");
    Expect(
        managed_store.LoadSkillsFactorySkill("knowledge-vault-replica-search")
            .has_value(),
        "managed staging must still retain the local common Skill records");
  }

  {
    const auto lifecycle_state = BuildRenderedState(16);
    naim::HostObservation failed_observation;
    failed_observation.node_name = "gpu-hostd";
    failed_observation.plane_name = lifecycle_state.plane_name;
    failed_observation.status = naim::HostObservationStatus::Failed;

    const auto assignments = plane_realization_service.BuildHostAssignments(
      lifecycle_state,
      artifacts_root.string(),
      42,
      {},
      {failed_observation},
      naim::EvaluateSchedulingPolicy(lifecycle_state));
    Expect(
      assignments.size() == 1,
      "explicit lifecycle start should still enqueue an assignment for an active node with failed observation");
    Expect(
      assignments.front().status_message.find("observation gate: failed") != std::string::npos,
      "assignment should keep the observation gate reason visible");

    naim::NodeAvailabilityOverride inactive_node;
    inactive_node.node_name = "gpu-hostd";
    inactive_node.availability = naim::NodeAvailability::Draining;
    const auto drained_assignments = plane_realization_service.BuildHostAssignments(
      lifecycle_state,
      artifacts_root.string(),
      43,
      {inactive_node},
      {failed_observation},
      naim::EvaluateSchedulingPolicy(lifecycle_state));
    Expect(
      drained_assignments.empty(),
      "explicit lifecycle start should still respect node availability overrides");
  }

  {
    // A plan compares the bundle with the plane of the same name. A plane that
    // was saved later does not change the plan. For planes of one second, the
    // store takes the first name as the latest plane.
    const fs::path bundle = temp_root / "bundle";
    fs::create_directories(bundle);
    auto content = serialized_v2;
    content["infer"]["replicas"] = 1;
    std::ofstream(bundle / "desired-state.v2.json") << content.dump();
    const auto plans = [&]() {
      return bundle_cli_service.ExecutePlanBundleAction(db_path.string(), bundle.string()).output +
             bundle_cli_service
                 .ExecutePlanHostOpsAction(db_path.string(), bundle.string(),
                                           artifacts_root.string(), std::nullopt)
                 .output;
    };
    const auto saved = [&]() {
      return std::tuple(store.LoadDesiredGeneration(stored_state->plane_name),
                        store.LoadHostAssignments(std::nullopt, std::nullopt, std::nullopt).size(),
                        store.LoadEvents().size());
    };
    const auto saved_before = saved();
    const auto before = plans();
    Expect(saved() == saved_before, "a plan must not change the stored data");
    auto other = *stored_state;
    other.plane_name = "a-later-plane";
    other.plane_mode = naim::PlaneMode::Compute;
    other.inference.runtime_engine = "custom";
    other.disks.clear();
    other.instances.clear();
    store.ReplaceDesiredState(other, 1, 0);
    const auto latest = store.LoadDesiredState();
    Expect(latest.has_value() && latest->plane_name == "a-later-plane",
           "the other plane must be the latest one");
    Expect(before.contains("bundle-plan:") && before.contains("host-op-plan:") &&
               plans() == before,
           "another plane must not change the plan of a bundle");
  }

  {
    // A bundle needs the same admission as a save of the plane.
    const fs::path bundle = temp_root / "unknown-node-bundle";
    fs::create_directories(bundle);
    auto content = serialized_v2;
    content["infer"]["replicas"] = 1;
    content["plane_name"] = "unknown-node-plane";
    content["placement"]["execution_node"] = "unknown-hostd";
    std::ofstream(bundle / "desired-state.v2.json") << content.dump();
    const auto reason_of = [](const auto& action) {
      try {
        action();
      } catch (const std::exception& error) {
        return std::string(error.what());
      }
      return std::string();
    };
    const auto reason = reason_of([&]() {
      (void)bundle_cli_service.ApplyDesiredState(
          std::cout, db_path.string(), naim::ImportPlaneBundle(bundle.string()),
          artifacts_root.string(), "test-unknown-node");
    });
    const auto imported = reason_of([&]() {
      (void)bundle_cli_service.ImportBundle(std::cout, db_path.string(), bundle.string());
    });
    const auto applied = reason_of([&]() {
      (void)bundle_cli_service.ApplyBundle(std::cout, db_path.string(), bundle.string(),
                                           artifacts_root.string());
    });
    Expect(reason.contains("unknown-hostd") && imported == reason && applied == reason,
           "a bundle with an unknown node: '" + reason + "', '" + imported + "', '" + applied + "'");
    Expect(!store.LoadPlane("unknown-node-plane").has_value(), "a refused bundle saves no plane");

    content["plane_mode"] = "";
    std::ofstream(bundle / "desired-state.v2.json") << content.dump();
    const auto empty_mode = reason_of([&]() { (void)naim::ImportPlaneBundle(bundle.string()); });
    Expect(empty_mode == "desired-state v2 plane_mode must be 'llm' or 'compute'",
           "a bundle with an empty plane_mode: '" + empty_mode + "'");
  }

  {
    auto content = serialized_v2;
    content["infer"]["replicas"] = 1;
    TestActionsAtTheSameTime(bundle_cli_service, temp_root / "same-time", content);
  }

  std::cout << "bundle_cli_service_tests passed\n";
  return 0;

}

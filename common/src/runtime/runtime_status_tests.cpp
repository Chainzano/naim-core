#include "naim/runtime/runtime_status.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::filesystem::path TempPath(const std::string& name) {
  const auto suffix =
      std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (name + "-" + std::to_string(suffix) + ".json");
}

void WriteText(const std::filesystem::path& path, const std::string& text) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  if (!output.is_open()) {
    throw std::runtime_error("failed to open temp file");
  }
  output << text;
}

void EmptyRuntimeStatusFilesAreTreatedAsMissing() {
  const auto path = TempPath("naim-runtime-status-empty-test");
  WriteText(path, "");
  const auto status = naim::LoadRuntimeStatusJson(path.string());
  Expect(!status.has_value(), "empty runtime status should be treated as missing");
  std::filesystem::remove(path);
  std::cout << "ok: empty-runtime-status-is-missing\n";
}

void PartialRuntimeStatusFilesAreTreatedAsMissing() {
  const auto path = TempPath("naim-runtime-status-partial-test");
  WriteText(path, "{");
  const auto status = naim::LoadRuntimeStatusJson(path.string());
  Expect(!status.has_value(), "partial runtime status should be treated as missing");
  std::filesystem::remove(path);
  std::cout << "ok: partial-runtime-status-is-missing\n";
}

void ValidRuntimeStatusFilesStillLoad() {
  const auto path = TempPath("naim-runtime-status-valid-test");
  naim::RuntimeStatus source;
  source.ready = true;
  source.launch_ready = true;
  source.inference_ready = true;
  source.runtime_phase = "running";
  source.runtime_quantization = "fp8";
  source.runtime_quantization_config = "/naim/shared/control/fp8/config.json";
  source.kv_cache_dtype = "fp8";
  source.calculate_kv_scales = true;
  source.reasoning_parser = "qwen3";
  source.tool_call_parser = "qwen3_coder";
  source.enable_auto_tool_choice = true;
  source.language_model_only = true;
  source.vllm_fp8_scale_artifact = "/naim/shared/control/fp8/scales";
  source.vllm_fp8_scale_policy = "required";
  source.vllm_tuned_config_folder = "/naim/shared/control/vllm-tuned-configs";
  naim::SaveRuntimeStatusJson(source, path.string());
  const auto status = naim::LoadRuntimeStatusJson(path.string());
  Expect(status.has_value(), "valid runtime status should load");
  Expect(status->ready, "valid runtime status should preserve ready flag");
  Expect(status->runtime_phase == "running", "valid runtime status should preserve phase");
  Expect(status->runtime_quantization == "fp8",
         "valid runtime status should preserve runtime quantization");
  Expect(status->runtime_quantization_config == "/naim/shared/control/fp8/config.json",
         "valid runtime status should preserve runtime quantization config");
  Expect(status->kv_cache_dtype == "fp8",
         "valid runtime status should preserve KV cache dtype");
  Expect(status->calculate_kv_scales,
         "valid runtime status should preserve calculate_kv_scales");
  Expect(status->reasoning_parser == "qwen3",
         "valid runtime status should preserve reasoning parser");
  Expect(status->tool_call_parser == "qwen3_coder",
         "valid runtime status should preserve tool call parser");
  Expect(status->enable_auto_tool_choice,
         "valid runtime status should preserve auto tool choice flag");
  Expect(status->language_model_only,
         "valid runtime status should preserve language-model-only flag");
  Expect(status->vllm_fp8_scale_artifact == "/naim/shared/control/fp8/scales",
         "valid runtime status should preserve vllm FP8 scale artifact");
  Expect(status->vllm_fp8_scale_policy == "required",
         "valid runtime status should preserve vllm FP8 scale policy");
  Expect(status->vllm_tuned_config_folder == "/naim/shared/control/vllm-tuned-configs",
         "valid runtime status should preserve vllm tuned config folder");
  std::filesystem::remove(path);
  std::cout << "ok: valid-runtime-status-loads\n";
}

void OfficeSummarySurvivesTheCodecs() {
  naim::OfficeRuntimeSummary summary{7, 3, 1, 2, 1, 4, 2, 5};
  naim::OfficeInboxItem permit;
  permit.kind = "approval";
  permit.id = "approval-3";
  permit.approval_kind = "action";
  permit.tool = "restart_service";
  permit.risk = "normal";
  permit.arguments_json = R"({"service":"web"})";
  permit.text = "agent-1 wants to run restart_service";
  permit.created_at = 42;
  summary.inbox.push_back(permit);
  naim::RuntimeStatus status;
  status.ready = true;
  status.office = summary;
  const auto loaded = naim::DeserializeRuntimeStatusJson(naim::SerializeRuntimeStatusJson(status));
  Expect(loaded.office.has_value() && loaded.office->agents == 7 &&
             loaded.office->pending_approvals == 4 && loaded.office->active_goals == 5,
         "the runtime status lost the office summary");
  Expect(loaded.office->inbox.size() == 1 && loaded.office->inbox.front().tool == "restart_service" &&
             loaded.office->inbox.front().risk == "normal" &&
             loaded.office->inbox.front().arguments_json == R"({"service":"web"})" &&
             loaded.office->inbox.front().created_at == 42,
         "the runtime status lost the office inbox");
  Expect(!naim::DeserializeRuntimeStatusJson(
              naim::SerializeRuntimeStatusJson(naim::RuntimeStatus{}))
              .office.has_value(),
         "a status without an office got an office summary");

  naim::RuntimeProcessStatus process;
  process.instance_name = "office-alpha";
  process.office = summary;
  const auto list =
      naim::DeserializeRuntimeStatusListJson(naim::SerializeRuntimeStatusListJson({process}));
  Expect(list.size() == 1 && list.front().office.has_value() &&
             list.front().office->working == 3 && list.front().office->open_questions == 2,
         "the instance status list lost the office summary");
  std::cout << "ok: office-summary-codecs\n";
}

void ReplicaHealthSurvivesBothStatusCodecs() {
  constexpr std::int64_t observed_at = 1797880000123;
  naim::RuntimeStatus status;
  status.replica_health_managed = true;
  status.replica_health_unix_ms = observed_at;
  status.replica_groups_expected = 2;
  status.replica_groups_ready = 1;
  status.replica_groups_degraded = 1;
  const auto restored =
      naim::DeserializeRuntimeStatusJson(naim::SerializeRuntimeStatusJson(status));
  Expect(restored.replica_health_managed && restored.replica_health_unix_ms == observed_at &&
             restored.replica_groups_expected == 2 && restored.replica_groups_ready == 1 &&
             restored.replica_groups_degraded == 1,
         "the infer status lost the replica counts or their observation time");

  naim::RuntimeProcessStatus gateway;
  gateway.instance_name = "infer-a";
  gateway.plane_name = "plane-a";
  gateway.replica_health = naim::ReplicaHealthStatus{
      .expected = 2, .ready = 1, .degraded = 1, .active_model_ready = true,
      .gateway_ready = true, .inference_ready = true, .launch_ready = false,
      .observed_at_unix_ms = observed_at,
  };
  naim::RuntimeProcessStatus other;
  other.instance_name = "ordinary-replica";
  other.plane_name = "plane-b";
  const auto processes = naim::DeserializeRuntimeStatusListJson(
      naim::SerializeRuntimeStatusListJson({gateway, other}));
  Expect(processes.size() == 2 && processes.front().replica_health &&
             !processes.back().replica_health && processes.front().plane_name == "plane-a",
         "per-plane replica health must stay with its reporting infer instance");
  const auto& health = *processes.front().replica_health;
  Expect(health.expected == 2 && health.ready == 1 && health.degraded == 1 &&
             health.active_model_ready && health.gateway_ready && health.inference_ready &&
             !health.launch_ready && health.observed_at_unix_ms == observed_at,
         "the instance status lost partial replica health");
  std::cout << "ok: replica-health-codecs\n";
}

}  // namespace

int runtime_status_tests() {
  try {
    EmptyRuntimeStatusFilesAreTreatedAsMissing();
    PartialRuntimeStatusFilesAreTreatedAsMissing();
    ValidRuntimeStatusFilesStillLoad();
    OfficeSummarySurvivesTheCodecs();
    ReplicaHealthSurvivesBothStatusCodecs();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "runtime_status_tests failed: " << error.what() << "\n";
    return 1;
  }
}

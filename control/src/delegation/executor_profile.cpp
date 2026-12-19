#include "naim/control/delegation/executor_profile.h"

#include <cstdint>
#include <set>
#include <string_view>

#include "naim/control/delegation/task_delegation.h"
#include "naim/control/training/training_controller_transport.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/http/controller_http_transport.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr std::string_view kTrainingWorkflow = "training-workflow";
const std::set<std::string> kFamilies = {"llm",      "training", "worker", "voice",
                                         "browsing", "skills",   "app",    "knowledge"};
// Only local policy sets these fields of a computation.
const std::set<std::string> kFixedGraphFields = {"node_name",
                                                 "gpu_ids",
                                                 "storage_node",
                                                 "operator_username",
                                                 "gpu_budget_hours",
                                                 "experiment_budget_id",
                                                 "base_model_path",
                                                 "output_root",
                                                 "credentials",
                                                 "controller_budget_source",
                                                 "environment",
                                                 "command",
                                                 "image"};

}  // namespace

json ExecutorProfile::Checked(const json& profile) {
  CheckContract(profile);
  CheckResources(profile);
  if (IsTrainingWorkflow(profile)) {
    CheckTrainingWorkflow(profile);
  } else {
    CheckRuntime(profile);
  }
  const bool prepares = profile.value("prepare_allowed", false);
  if ((IsTrainingWorkflow(profile) || prepares) &&
      (profile.at("executor_user_id").get<int>() <= 0 ||
       profile.at("executor_key_id").get<std::string>().empty())) {
    Refuse("Select an existing local executor account and MCP key.");
  }
  if (prepares) {
    CheckPreparation(profile);
  }
  for (const auto& user : profile.at("allowed_user_ids")) {
    if (!user.is_number_integer() || user <= 0) {
      Refuse("Select explicit local user IDs.");
    }
  }
  return profile;
}

bool ExecutorProfile::IsTrainingWorkflow(const json& profile) {
  return Driver(profile) == kTrainingWorkflow;
}

std::string ExecutorProfile::Digest(const json& profile) {
  return naim::ComputeSha256Hex(profile.dump());
}

json ExecutorProfile::BuildRequest(const json& profile, const json& task) {
  const auto input = TrainingExecutorParameters({{"parameters", profile.at("input_schema")}},
                                                task.at("input"));
  json request = profile.at("request_template");
  for (const auto& [name, value] : input.items()) {
    if (!profile.at("input_bindings").contains(name)) {
      throw TaskDelegationError("invalid_input",
                                "The task input has no approved executor binding.");
    }
    const auto pointer = profile.at("input_bindings").at(name).get<std::string>();
    request[json::json_pointer(pointer)] = value;
  }
  return request;
}

void ExecutorProfile::CheckContract(const json& profile) {
  const auto operation = profile.at("operation").get<std::string>();
  const auto split = operation.find('.');
  if (split == std::string::npos || split + 1 == operation.size() ||
      !kFamilies.contains(operation.substr(0, split)) || operation.size() > 128 ||
      profile.dump().size() > 65536 || !profile.at("input_schema").is_object() ||
      profile.at("input_schema").value("type", std::string{}) != "object" ||
      profile.at("input_schema").value("additionalProperties", true) ||
      !profile.at("input_bindings").is_object() ||
      !profile.at("request_template").is_object() ||
      !profile.at("allowed_user_ids").is_array() || profile.at("allowed_user_ids").empty() ||
      profile.at("allowed_user_ids").size() > 128) {
    Refuse("Use a bounded typed executor profile and explicit users.");
  }
  CheckLocalReferences(profile.at("input_schema"));
  for (const auto& [name, pointer] : profile.at("input_bindings").items()) {
    if (!profile.at("input_schema").at("properties").contains(name)) {
      Refuse("Declare every bound input in the executor schema.");
    }
    const auto path = pointer.get<std::string>();
    if (path.empty() || path.front() != '/' || path.size() > 256) {
      Refuse("Use bounded JSON input bindings.");
    }
    (void)json::json_pointer(path);
  }
}

void ExecutorProfile::CheckResources(const json& profile) {
  const auto slots = profile.at("slots").get<int>();
  const auto memory = profile.at("memory_bytes").get<std::int64_t>();
  const auto runtime = profile.at("runtime").get<std::string>();
  if (slots < 0 || slots > 32 || memory < 0 || memory > (1LL << 50) || runtime.empty() ||
      runtime.size() > 128) {
    Refuse("Use bounded runtime resources.");
  }
  const auto& backend = profile.at("backend");
  if (backend != "cpu" && backend != "cuda" && backend != "rocm" && backend != "vulkan") {
    Refuse("Select the actual CPU, CUDA, ROCm or Vulkan backend.");
  }
  const auto driver = Driver(profile);
  if (backend == "vulkan" &&
      (driver == kTrainingWorkflow ||
       !profile.at("operation").get<std::string>().starts_with("llm."))) {
    Refuse("Vulkan executor profiles support LLM inference only.");
  }
  if (driver != "http" && driver != kTrainingWorkflow) {
    Refuse("Use an existing runtime or Training workflow executor.");
  }
}

void ExecutorProfile::CheckRuntime(const json& profile) {
  const auto format = profile.value("request_format", std::string("json"));
  if (format != "json" &&
      !(format == "pcm-s16le" && profile.at("operation") == "voice.transcribe" &&
        profile.at("path") == "/v1/transcribe/pcm")) {
    Refuse("Use JSON or the registered mono 16 kHz PCM voice request.");
  }
  const auto target =
      ParseControllerEndpointTarget(TrainingControllerEndpoint(profile.at("endpoint")));
  if (target.host != "127.0.0.1" && target.host != "::1") {
    Refuse("Bind task execution to a node-local runtime address.");
  }
  const auto path = profile.at("path").get<std::string>();
  if (!path.starts_with("/v1/") || path.find_first_of("?#\r\n") != std::string::npos ||
      path.find("..") != std::string::npos) {
    Refuse("Bind the operation to a runtime API path.");
  }
}

void ExecutorProfile::CheckTrainingWorkflow(const json& profile) {
  const auto& operation = profile.at("operation");
  if (operation != "training.run" && operation != "worker.run") {
    Refuse("Use Training workflows for registered computation jobs.");
  }
  const auto& nodes = profile.at("admission_nodes");
  if (!nodes.is_array() || nodes.empty() || nodes.size() > 32) {
    Refuse("Declare the local hosts required by the computation template.");
  }
  for (const auto& node : nodes) {
    if (!node.is_string() || node.get<std::string>().empty() ||
        node.get<std::string>().size() > 128) {
      Refuse("Select bounded local computation host names.");
    }
  }
  for (const auto& binding : profile.at("input_bindings")) {
    CheckGraphBinding(binding.get<std::string>());
  }
}

void ExecutorProfile::CheckGraphBinding(const std::string& pointer) {
  constexpr std::string_view kNodes = "/graph/nodes/";
  const auto settings = pointer.find("/settings/", kNodes.size());
  const auto index = settings == std::string::npos
                         ? std::string{}
                         : pointer.substr(kNodes.size(), settings - kNodes.size());
  if (!pointer.starts_with(kNodes) || index.empty() ||
      index.find_first_not_of("0123456789") != std::string::npos ||
      pointer.find('~') != std::string::npos) {
    Refuse("Bind computation inputs to individual approved graph fields.");
  }
  for (const auto& field : kFixedGraphFields) {
    if (pointer.ends_with("/" + field) ||
        pointer.find("/" + field + "/") != std::string::npos) {
      Refuse("Keep computation resource and credential fields in local policy.");
    }
  }
}

void ExecutorProfile::CheckPreparation(const json& profile) {
  if (!profile.contains("preparation") || !profile.at("preparation").is_object()) {
    Refuse("Declare a local preparation request before enabling it.");
  }
  const auto& preparation = profile.at("preparation");
  if (IsTrainingWorkflow(profile) || preparation.empty() || preparation.size() > 3) {
    Refuse("Prepare only a declared local HTTP executor.");
  }
  for (const auto& [name, value] : preparation.items()) {
    if (name != "path" && name != "body" && name != "start_plane") {
      Refuse("Use only approved model and runtime preparation fields.");
    }
  }
  if (preparation.contains("path") &&
      (preparation.at("path") != "/api/v1/model-library/download" ||
       !preparation.at("body").is_object())) {
    Refuse("Use the registered local model materialization service.");
  }
  if (!preparation.contains("path") && !preparation.contains("start_plane")) {
    Refuse("Declare model materialization or an existing local plane.");
  }
  if (preparation.contains("start_plane")) {
    const auto plane = preparation.at("start_plane").get<std::string>();
    if (plane.empty() || plane.size() > 128 ||
        plane.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQR"
                                "STUVWXYZ0123456789-_") != std::string::npos) {
      Refuse("Select one existing local runtime plane.");
    }
  }
}

void ExecutorProfile::CheckLocalReferences(const json& schema) {
  if (schema.is_object()) {
    for (const auto& [key, value] : schema.items()) {
      if (key == "$ref" &&
          (!value.is_string() || !value.get<std::string>().starts_with("#/"))) {
        Refuse("Use local executor schema references.");
      }
      CheckLocalReferences(value);
    }
  } else if (schema.is_array()) {
    for (const auto& value : schema) {
      CheckLocalReferences(value);
    }
  }
}

std::string ExecutorProfile::Driver(const json& profile) {
  return profile.value("driver", std::string("http"));
}

void ExecutorProfile::Refuse(const std::string& message) {
  throw TaskDelegationError("invalid_profile", message);
}

}  // namespace naim::controller

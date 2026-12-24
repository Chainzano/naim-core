#include "naim/control/delegation/task_executor.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <optional>
#include <set>
#include <thread>
#include <vector>

#include "naim/control/delegation/executor_profile.h"
#include "naim/control/delegation/task_runtime_transport.h"
#include "naim/control/delegation/training_task_run.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/planning/node_load.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr std::size_t kMaxPcmBytes = 2 * 1024 * 1024;

}  // namespace

TaskExecutor::TaskExecutor(const std::string& database, const ExecutorProfiles& profiles,
                           const LocalController& controller, const TelemetryLiveStore& telemetry)
    : database_(database),
      telemetry_(telemetry),
      profiles_(profiles),
      local_(database, controller) {}

json TaskExecutor::Capabilities(const std::string& operation) const {
  json result = json::array();
  const naim::NodeLoadSnapshot controller_load = naim::ToNodeLoadSnapshot(
      telemetry_.BuildTotalWorkload(),
      // Controller-level live aggregate: not freshness-classified, so no
      // frame timestamp (observed_at_ms = 0).
      /*node_name=*/std::string{},
      /*observed_at_ms=*/0);
  for (const auto& profile : MergedProfiles()) {
    if (!operation.empty() && profile.at("operation") != operation) {
      continue;
    }
    const double load = profile.at("backend") == "cpu"
                            ? controller_load.cpu
                            : std::max(controller_load.cpu, controller_load.gpu);
    json capability = {
        {"operation", profile.at("operation")},
        {"runtime", profile.at("runtime")},
        {"backend", profile.at("backend")},
        {"platform", profile.at("platform")},
        {"model", profile.value("model", std::string{})},
        {"available_slots",
         load >= overload_threshold_ ? 0 : profile.at("slots").get<int>()},
        {"available_memory_bytes", profile.at("memory_bytes")},
        {"ready", IsReady(profile)},
        {"prepare_allowed", profile.value("prepare_allowed", false)},
        {"profile_digest", ExecutorProfile::Digest(profile)}};
    // The executor source: "plane" for the derived catalog (carrying the
    // plane name the sender's task journal records), "profile" for the
    // manual registry. Observability only — no consumer decision depends
    // on it.
    capability["source"] = profile.value("source", std::string("profile"));
    if (profile.contains("plane_name"))
      capability["plane_name"] = profile.at("plane_name");
    result.push_back(std::move(capability));
  }
  return result;
}

std::vector<json> TaskExecutor::MergedProfiles(json* left_out) const {
  std::vector<json> result;
  const json loaded = profiles_.Load(left_out);
  if (loaded.is_array()) {
    for (const auto& profile : loaded)
      result.push_back(profile);
  }
  std::set<std::string> runtimes;
  for (const auto& profile : result)
    runtimes.insert(profile.value("runtime", std::string{}));
  // Plane-derived executors merge BEHIND the manual registry: a manual
  // profile with the same runtime id wins (the administrator override), and
  // a derivation failure degrades to the manual registry only — it never
  // breaks the advertised capabilities.
  if (plane_executors_enabled_) {
    try {
      naim::ControllerStore store(database_);
      store.Initialize();
      for (const auto& profile : plane_executors_.Profiles(store)) {
        const auto runtime = profile.at("runtime").get<std::string>();
        if (!runtimes.insert(runtime).second)
          continue;
        result.push_back(profile);
      }
    } catch (const std::exception& error) {
      std::cerr << "delegation plane_executors derivation skipped: "
                << error.what() << "\n";
    }
  }
  return result;
}

json TaskExecutor::Executors(json* left_out) const { return MergedProfiles(left_out); }

void TaskExecutor::Prepare(const json& capability,
                           const TaskDelegation::Cancelled& cancelled) const {
  const auto profile = profiles_.Find(capability);
  if (!profile.value("prepare_allowed", false)) {
    throw TaskDelegationError("preparation_denied", "Runtime preparation is not approved.");
  }
  const auto preparation = profile.at("preparation");
  // The complete materialization request is local policy. Peer input never
  // chooses a source URL, output path, image or shell command.
  if (preparation.contains("path") && !cancelled()) {
    (void)local_.Call(profile, "POST", preparation.at("path"), preparation.at("body"));
  }
  if (preparation.contains("start_plane") && !cancelled()) {
    (void)local_.Call(
        profile, "POST",
        "/api/v1/planes/" + preparation.at("start_plane").get<std::string>() + "/start",
        json::object());
  }
  while (!cancelled()) {
    try {
      if (TaskRuntimeTransport::IsReady(profile.at("endpoint").get<std::string>())) {
        return;
      }
    } catch (const TaskDelegationError&) {
      // A runtime can be temporarily unavailable while materialization runs.
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  throw TaskDelegationError("preparation_cancelled", "Task runtime preparation was cancelled.");
}

json TaskExecutor::Execute(const json& task, const json& capability,
                           const TaskDelegation::Emit& emit,
                           const TaskDelegation::Cancelled& cancelled) const {
  const auto profile = profiles_.Find(capability);
  const auto body = ExecutorProfile::BuildRequest(profile, task);
  if (ExecutorProfile::IsTrainingWorkflow(profile)) {
    return TrainingTaskRun(local_, profile, task, body).Execute(emit, cancelled);
  }
  return ExecuteOnRuntime(task, profile, body, emit, cancelled);
}

bool TaskExecutor::IsReady(const json& profile) const {
  if (ExecutorProfile::IsTrainingWorkflow(profile)) {
    return AreNodesConnected(profile.at("admission_nodes"));
  }
  if (profile.at("slots").get<int>() <= 0) {
    return false;
  }
  try {
    return TaskRuntimeTransport::IsReady(profile.at("endpoint").get<std::string>());
  } catch (const std::exception&) {
    return false;
  }
}

bool TaskExecutor::AreNodesConnected(const json& nodes) const {
  ControllerStore store(database_);
  return std::ranges::all_of(nodes, [&](const json& name) {
    const auto host = store.LoadRegisteredHost(name.get<std::string>());
    if (!host || host->registration_state != "registered" ||
        host->session_state != "connected") {
      return false;
    }
    const auto age = ControllerTimeSupport::HeartbeatAgeSeconds(host->last_heartbeat_at);
    return age && *age >= 0 && *age <= 60;
  });
}

json TaskExecutor::ExecuteOnRuntime(const json& task, const json& profile, const json& body,
                                    const TaskDelegation::Emit& emit,
                                    const TaskDelegation::Cancelled& cancelled) {
  const bool pcm = profile.value("request_format", std::string("json")) == "pcm-s16le";
  TaskRuntimeTransport::Request request;
  request.url =
      profile.at("endpoint").get<std::string>() + profile.at("path").get<std::string>();
  request.body = pcm ? DecodePcm(body) : body.dump();
  request.content_type =
      pcm ? "audio/pcm;rate=16000;channels=1;encoding=pcm_s16le" : "application/json";
  request.stream = !pcm && body.value("stream", false);
  const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
  request.timeout_ms =
      std::max<std::int64_t>(1, task.at("deadline_ms").get<std::int64_t>() - now);
  HttpResponse response;
  try {
    response = TaskRuntimeTransport::Post(request, emit, cancelled);
  } catch (const TaskDelegationError&) {
    // Closing a connection cannot prove that a runtime stopped its work.
    // Keep the reservation until the local operator checks the backend.
    throw TaskDelegationError("executor_state_unknown",
                              "The runtime outcome needs reconciliation.");
  }
  if (response.status_code < 200 || response.status_code >= 300) {
    throw TaskDelegationError("executor_refused", "The runtime refused the task input.");
  }
  const std::vector<unsigned char> bytes(response.body.begin(), response.body.end());
  return {{"status_code", response.status_code},
          {"body_base64", naim::EncodeBytesBase64(bytes)},
          {"content_type", response.content_type}};
}

std::string TaskExecutor::DecodePcm(const json& body) {
  if (body.size() != 1 || !body.at("audio_base64").is_string()) {
    throw TaskDelegationError("invalid_input", "Use one bounded base64 PCM audio field.");
  }
  const auto audio = naim::DecodeBytesBase64(body.at("audio_base64"));
  if (audio.empty() || audio.size() > kMaxPcmBytes || audio.size() % 2 != 0) {
    throw TaskDelegationError("invalid_input", "Use bounded mono signed 16-bit PCM samples.");
  }
  return {audio.begin(), audio.end()};
}

}  // namespace naim::controller

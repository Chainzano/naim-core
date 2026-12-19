#include "naim/api/delegation/task_delegation_http.h"

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/telemetry/telemetry_live_store.h"
#include "naim/control/training/training_controller_transport.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/http/controller_request_context.h"
#include "naim/http/http_request_reader.h"
#include "naim/planning/node_load.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include <algorithm>
#include <chrono>
#include <curl/curl.h>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <thread>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
constexpr auto ProfilesKey = "delegation.executor-profiles";
constexpr std::size_t Maximum = 1024 * 1024;
const std::set<std::string> Families = {"llm",   "training", "worker",
                                        "voice", "browsing", "skills",
                                        "app",   "knowledge"};

HttpResponse Reply(int status, const Json &body) {
  return {
      status, "application/json", body.dump(), {{"Cache-Control", "no-store"}}};
}
std::int64_t Now() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
// Executor label for the operator UI: "http://10.0.0.5:8181/..." displays as
// "10.0.0.5:8181". Unparseable endpoints display as an empty label and the
// UI falls back to the shortened peer fingerprint.
std::string EndpointLabel(const std::string &endpoint) {
  const auto scheme_end = endpoint.find("://");
  const std::size_t begin =
      scheme_end == std::string::npos ? 0 : scheme_end + 3;
  const std::size_t end = endpoint.find('/', begin);
  const std::size_t last = end == std::string::npos ? endpoint.size() : end;
  if (last <= begin)
    return std::string{};
  return endpoint.substr(begin, last - begin);
}
[[noreturn]] void Fail(const std::string &code, const std::string &message) {
  throw TaskDelegationError(code, message);
}
struct Transfer {
  std::string body;
  TaskDelegation::Emit emit;
  TaskDelegation::Cancelled cancelled;
  bool stream = false;
  bool failed = false;
};
std::size_t Receive(char *bytes, std::size_t size, std::size_t count,
                    void *data) {
  auto &transfer = *static_cast<Transfer *>(data);
  if (size && count > std::numeric_limits<std::size_t>::max() / size)
    return 0;
  const auto length = size * count;
  try {
    if (transfer.cancelled && transfer.cancelled())
      return 0;
    if (transfer.stream) {
      // Transport chunks are opaque data. They cannot become instructions or
      // executable HTTP headers on the origin Controller.
      const std::vector<unsigned char> chunk(bytes, bytes + length);
      if (length > 45000 ||
          !transfer.emit({{"data_base64", naim::EncodeBytesBase64(chunk)}})) {
        transfer.failed = true;
        return 0;
      }
    } else {
      if (length > Maximum - transfer.body.size())
        return 0;
      transfer.body.append(bytes, length);
    }
    return length;
  } catch (...) {
    return 0;
  }
}
int Progress(void *data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  auto &transfer = *static_cast<Transfer *>(data);
  try {
    return transfer.cancelled && transfer.cancelled() ? 1 : 0;
  } catch (...) {
    return 1;
  }
}
HttpResponse Http(const std::string &url, const std::string &method,
                  const std::string &body, std::int64_t timeout_ms,
                  const TaskDelegation::Emit &emit = {},
                  const TaskDelegation::Cancelled &cancelled = {},
                  bool stream = false,
                  const std::string &content_type = "application/json") {
  // Reuse NAIM's URL normalization and libcurl initialization. Credentials,
  // redirects and environment proxy routing are excluded on executor calls.
  (void)TrainingControllerEndpoint(url);
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> client(curl_easy_init(),
                                                             curl_easy_cleanup);
  const auto content_header = "Content-Type: " + content_type;
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(
      curl_slist_append(nullptr, content_header.c_str()), curl_slist_free_all);
  if (!client || !headers)
    Fail("transport_unavailable", "The task transport is unavailable.");
  Transfer transfer{{}, emit, cancelled, stream, false};
#define TASK_OPTION(option, value)                                             \
  if (curl_easy_setopt(client.get(), option, value) != CURLE_OK)               \
  Fail("transport_unavailable", "Cannot configure the task transport.")
  TASK_OPTION(CURLOPT_URL, url.c_str());
  TASK_OPTION(CURLOPT_CUSTOMREQUEST, method.c_str());
  TASK_OPTION(CURLOPT_POSTFIELDS, body.c_str());
  TASK_OPTION(CURLOPT_POSTFIELDSIZE_LARGE,
              static_cast<curl_off_t>(body.size()));
  TASK_OPTION(CURLOPT_HTTPHEADER, headers.get());
  TASK_OPTION(CURLOPT_CONNECTTIMEOUT_MS, std::min<long>(2000, timeout_ms));
  TASK_OPTION(CURLOPT_TIMEOUT_MS, static_cast<long>(timeout_ms));
  TASK_OPTION(CURLOPT_NOSIGNAL, 1L);
  TASK_OPTION(CURLOPT_FOLLOWLOCATION, 0L);
  TASK_OPTION(CURLOPT_PROXY, "");
  TASK_OPTION(CURLOPT_PROTOCOLS_STR, "http,https");
  TASK_OPTION(CURLOPT_SSL_VERIFYPEER, 1L);
  TASK_OPTION(CURLOPT_SSL_VERIFYHOST, 2L);
  TASK_OPTION(CURLOPT_WRITEFUNCTION, Receive);
  TASK_OPTION(CURLOPT_WRITEDATA, &transfer);
  TASK_OPTION(CURLOPT_NOPROGRESS, 0L);
  TASK_OPTION(CURLOPT_XFERINFOFUNCTION, Progress);
  TASK_OPTION(CURLOPT_XFERINFODATA, &transfer);
#undef TASK_OPTION
  const auto code = curl_easy_perform(client.get());
  long status = 0;
  curl_easy_getinfo(client.get(), CURLINFO_RESPONSE_CODE, &status);
  char *response_type = nullptr;
  curl_easy_getinfo(client.get(), CURLINFO_CONTENT_TYPE, &response_type);
  if (code != CURLE_OK)
    Fail(transfer.failed ? "stream_backpressure" : "transport_failed",
         "The task transport did not complete.");
  return {static_cast<int>(status),
          response_type ? response_type : "application/octet-stream",
          transfer.body,
          {}};
}

void LocalSchema(const Json &schema) {
  if (schema.is_object())
    for (const auto &[key, value] : schema.items()) {
      if (key == "$ref" &&
          (!value.is_string() || !value.get<std::string>().starts_with("#/")))
        Fail("invalid_profile", "Use local executor schema references.");
      LocalSchema(value);
    }
  else if (schema.is_array())
    for (const auto &value : schema)
      LocalSchema(value);
}
Json Input(const Json &task, const Json &profile) {
  const auto input = TrainingExecutorParameters(
      {{"parameters", profile.at("input_schema")}}, task.at("input"));
  Json body = profile.at("request_template");
  for (const auto &[name, value] : input.items()) {
    if (!profile.at("input_bindings").contains(name))
      Fail("invalid_input", "The task input has no approved executor binding.");
    const auto pointer =
        profile.at("input_bindings").at(name).get<std::string>();
    body[Json::json_pointer(pointer)] = value;
  }
  return body;
}
} // namespace

TaskDelegationHttp::TaskDelegationHttp(std::string database)
    : database_(std::move(database)),
      tasks_(database_ + ".delegation",
             {[this](const std::string &operation) {
                return Capabilities(operation);
              },
              [this](const Json &task, const Json &capability,
                     const TaskDelegation::Cancelled &cancelled) {
                Prepare(task, capability, cancelled);
              },
              [this](const Json &task, const Json &capability,
                     const TaskDelegation::Emit &emit,
                     const TaskDelegation::Cancelled &cancelled) {
                return Execute(task, capability, emit, cancelled);
              }},
             [](const std::string &endpoint, const Json &envelope) {
               return SendControllerPeerMessage(
                   endpoint, "/api/v1/delegation/exchange", envelope, 2000);
             }) {}

void TaskDelegationHttp::SetLocalRequest(LocalRequest request) {
  local_request_ = std::move(request);
}

Json TaskDelegationHttp::Profiles(Json *left_out) const {
  ControllerStore store(database_);
  const auto profiles = store.LoadControllerSetting(ProfilesKey);
  auto loaded = profiles ? Json::parse(*profiles) : Json::array();
  if (!loaded.is_array() || loaded.size() > 32)
    Fail("invalid_profile", "Use a bounded executor profile list.");
  auto valid = Json::array();
  for (std::size_t index = 0; index < loaded.size(); ++index) {
    try {
      valid.push_back(CheckedProfile(loaded.at(index)));
    } catch (const std::exception &error) {
      std::cerr << "[naim-controller] stored executor profile " << index
                << " is not valid and is not used: " << error.what() << "\n";
      if (left_out != nullptr)
        left_out->push_back({{"index", index}, {"error", error.what()}});
    }
  }
  return valid;
}

Json TaskDelegationHttp::CheckedProfile(const Json &profile) {
  const auto operation = profile.at("operation").get<std::string>();
  const auto split = operation.find('.');
  if (split == std::string::npos || split + 1 == operation.size() ||
      !Families.contains(operation.substr(0, split)) ||
      operation.size() > 128 || profile.dump().size() > 65536 ||
      !profile.at("input_schema").is_object() ||
      profile.at("input_schema").value("type", std::string{}) != "object" ||
      profile.at("input_schema").value("additionalProperties", true) ||
      !profile.at("input_bindings").is_object() ||
      !profile.at("request_template").is_object() ||
      !profile.at("allowed_user_ids").is_array() ||
      profile.at("allowed_user_ids").empty() ||
      profile.at("allowed_user_ids").size() > 128)
    Fail("invalid_profile",
         "Use a bounded typed executor profile and explicit users.");
  LocalSchema(profile.at("input_schema"));
  for (const auto &[name, pointer] : profile.at("input_bindings").items()) {
    if (!profile.at("input_schema").at("properties").contains(name))
      Fail("invalid_profile",
           "Declare every bound input in the executor schema.");
    const auto path = pointer.get<std::string>();
    if (path.empty() || path.front() != '/' || path.size() > 256)
      Fail("invalid_profile", "Use bounded JSON input bindings.");
    (void)Json::json_pointer(path);
  }
  const auto slots = profile.at("slots").get<int>();
  const auto memory = profile.at("memory_bytes").get<std::int64_t>();
  const auto runtime = profile.at("runtime").get<std::string>();
  if (slots < 0 || slots > 32 || memory < 0 || memory > (1LL << 50) ||
      runtime.empty() || runtime.size() > 128)
    Fail("invalid_profile", "Use bounded runtime resources.");
  if (profile.at("backend") != "cpu" && profile.at("backend") != "cuda" &&
      profile.at("backend") != "rocm" && profile.at("backend") != "vulkan")
    Fail("invalid_profile",
         "Select the actual CPU, CUDA, ROCm or Vulkan backend.");
  const auto driver = profile.value("driver", std::string("http"));
  if (profile.at("backend") == "vulkan" &&
      (driver == "training-workflow" || !operation.starts_with("llm.")))
    Fail("invalid_profile",
         "Vulkan executor profiles support LLM inference only.");
  if (driver != "http" && driver != "training-workflow")
    Fail("invalid_profile",
         "Use an existing runtime or Training workflow executor.");
  if (driver == "http") {
    const auto format = profile.value("request_format", std::string("json"));
    if (format != "json" &&
        !(format == "pcm-s16le" && operation == "voice.transcribe" &&
          profile.at("path") == "/v1/transcribe/pcm"))
      Fail("invalid_profile",
           "Use JSON or the registered mono 16 kHz PCM voice request.");
    const auto endpoint = TrainingControllerEndpoint(profile.at("endpoint"));
    const auto target = ParseControllerEndpointTarget(endpoint);
    if (target.host != "127.0.0.1" && target.host != "::1")
      Fail("invalid_profile",
           "Bind task execution to a node-local runtime address.");
    const auto path = profile.at("path").get<std::string>();
    if (!path.starts_with("/v1/") ||
        path.find_first_of("?#\r\n") != std::string::npos ||
        path.find("..") != std::string::npos)
      Fail("invalid_profile", "Bind the operation to a runtime API path.");
  } else if (operation != "training.run" && operation != "worker.run") {
    Fail("invalid_profile",
         "Use Training workflows for registered computation jobs.");
  }
  if (driver == "training-workflow") {
    if (!profile.at("admission_nodes").is_array() ||
        profile.at("admission_nodes").empty() ||
        profile.at("admission_nodes").size() > 32)
      Fail("invalid_profile",
           "Declare the local hosts required by the computation template.");
    for (const auto &node : profile.at("admission_nodes"))
      if (!node.is_string() || node.get<std::string>().empty() ||
          node.get<std::string>().size() > 128)
        Fail("invalid_profile", "Select bounded local computation host names.");
    const std::set<std::string> fixed = {"node_name",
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
    for (const auto &binding : profile.at("input_bindings")) {
      const auto pointer = binding.get<std::string>();
      const auto settings = pointer.find("/settings/", 13);
      const auto index = settings == std::string::npos
                             ? std::string{}
                             : pointer.substr(13, settings - 13);
      if (!pointer.starts_with("/graph/nodes/") || index.empty() ||
          index.find_first_not_of("0123456789") != std::string::npos ||
          pointer.find('~') != std::string::npos)
        Fail("invalid_profile",
             "Bind computation inputs to individual approved graph fields.");
      for (const auto &field : fixed)
        if (pointer.ends_with("/" + field) ||
            pointer.find("/" + field + "/") != std::string::npos)
          Fail("invalid_profile", "Keep computation resource and credential "
                                  "fields in local policy.");
    }
  }
  if (driver == "training-workflow" ||
      profile.value("prepare_allowed", false)) {
    if (profile.at("executor_user_id").get<int>() <= 0 ||
        profile.at("executor_key_id").get<std::string>().empty())
      Fail("invalid_profile",
           "Select an existing local executor account and MCP key.");
  }
  if (profile.value("prepare_allowed", false) &&
      (!profile.contains("preparation") ||
       !profile.at("preparation").is_object()))
    Fail("invalid_profile",
         "Declare a local preparation request before enabling it.");
  if (profile.value("prepare_allowed", false)) {
    const auto &preparation = profile.at("preparation");
    if (driver != "http" || preparation.empty() || preparation.size() > 3)
      Fail("invalid_profile", "Prepare only a declared local HTTP executor.");
    for (const auto &[name, value] : preparation.items())
      if (name != "path" && name != "body" && name != "start_plane")
        Fail("invalid_profile",
             "Use only approved model and runtime preparation fields.");
    if (preparation.contains("path") &&
        (preparation.at("path") != "/api/v1/model-library/download" ||
         !preparation.at("body").is_object()))
      Fail("invalid_profile",
           "Use the registered local model materialization service.");
    if (!preparation.contains("path") && !preparation.contains("start_plane"))
      Fail("invalid_profile",
           "Declare model materialization or an existing local plane.");
    if (preparation.contains("start_plane")) {
      const auto plane = preparation.at("start_plane").get<std::string>();
      if (plane.empty() || plane.size() > 128 ||
          plane.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQR"
                                  "STUVWXYZ0123456789-_") != std::string::npos)
        Fail("invalid_profile", "Select one existing local runtime plane.");
    }
  }
  for (const auto &user : profile.at("allowed_user_ids"))
    if (!user.is_number_integer() || user <= 0)
      Fail("invalid_profile", "Select explicit local user IDs.");
  // Store only public configuration fields. Receiver-local templates contain
  // resource locations; they are never included in peer capabilities.
  return profile;
}

Json TaskDelegationHttp::Capabilities(const std::string &operation) const {
  Json result = Json::array();
  const naim::NodeLoadSnapshot controller_load = naim::ToNodeLoadSnapshot(
      TelemetryLiveStore::Instance().BuildTotalWorkload(),
      // Controller-level live aggregate: not freshness-classified, so no
      // frame timestamp (observed_at_ms = 0).
      /*node_name=*/std::string{},
      /*observed_at_ms=*/0);
  for (const auto &profile : Profiles()) {
    if (!operation.empty() && profile.at("operation") != operation)
      continue;
    const auto driver = profile.value("driver", std::string("http"));
    bool ready = driver == "training-workflow";
    if (driver == "training-workflow") {
      ControllerStore store(database_);
      for (const auto &name : profile.at("admission_nodes")) {
        const auto host = store.LoadRegisteredHost(name.get<std::string>());
        const auto age = host ? ControllerTimeSupport::HeartbeatAgeSeconds(
                                    host->last_heartbeat_at)
                              : std::nullopt;
        if (!host || host->registration_state != "registered" ||
            host->session_state != "connected" || !age || *age < 0 || *age > 60)
          ready = false;
      }
    }
    if (driver == "http" && profile.at("slots").get<int>() > 0) {
      try {
        const auto health =
            Http(profile.at("endpoint").get<std::string>() + "/health", "GET",
                 "", 100);
        const auto state = Json::parse(health.body, nullptr, false);
        ready = health.status_code == 200 &&
                (!state.is_object() || state.value("ready", true));
      } catch (const std::exception &) {
        ready = false;
      }
    }
    const double load = profile.at("backend") == "cpu"
                            ? controller_load.cpu
                            : std::max(controller_load.cpu,
                                       controller_load.gpu);
    result.push_back(
        {{"operation", profile.at("operation")},
         {"runtime", profile.at("runtime")},
         {"backend", profile.at("backend")},
         {"platform", profile.at("platform")},
         {"model", profile.value("model", std::string{})},
         {"available_slots", load >= 0.5 ? 0 : profile.at("slots").get<int>()},
         {"available_memory_bytes", profile.at("memory_bytes")},
         {"ready", ready},
         {"prepare_allowed", profile.value("prepare_allowed", false)},
         {"profile_digest", naim::ComputeSha256Hex(profile.dump())}});
  }
  return result;
}

Json TaskDelegationHttp::Profile(const Json &capability) const {
  for (const auto &profile : Profiles())
    if (profile.at("runtime") == capability.at("runtime") &&
        profile.at("operation") == capability.at("operation"))
      if (capability.at("profile_digest") ==
          naim::ComputeSha256Hex(profile.dump()))
        return CheckedProfile(profile);
  Fail("executor_revoked", "The task executor profile was removed.");
}

Json TaskDelegationHttp::Local(const Json &profile, const std::string &method,
                               const std::string &path, const Json &body) {
  if (!local_request_)
    Fail("executor_unavailable",
         "The local Controller executor is unavailable.");
  const auto actor = profile.at("executor_user_id").get<int>();
  ControllerStore store(database_);
  const auto user = store.LoadUserById(actor);
  if (!user || (user->role != "admin" && user->role != "training_operator"))
    Fail("executor_denied",
         "The configured local executor account is unavailable.");
  HttpRequest request;
  request.method = method;
  request.path = path;
  request.body = body.dump();
  const auto key_id = profile.at("executor_key_id").get<std::string>();
  const auto key = McpKeys(database_).Read(key_id);
  const std::string module = path.starts_with("/api/v1/training/") ? "training"
                             : path.starts_with("/api/v1/planes/") ? "planes"
                                                                   : "models";
  if (key.at("owner_user_id") != actor ||
      !McpKeys::Allows(key, module, method != "GET"))
    Fail("executor_denied",
         "The local executor key no longer grants the operation.");
  request.mcp_identity = McpRequestIdentity{actor, key_id, false};
  request.headers["content-type"] = "application/json";
  const ControllerRequestContext::Scope scope(request);
  const auto response = local_request_(request);
  if (response.status_code < 200 || response.status_code >= 300)
    Fail("executor_refused",
         "The local Controller refused the task operation.");
  return Json::parse(response.body);
}

void TaskDelegationHttp::Prepare(const Json &, const Json &capability,
                                 const TaskDelegation::Cancelled &cancelled) {
  const auto profile = Profile(capability);
  if (!profile.value("prepare_allowed", false))
    Fail("preparation_denied", "Runtime preparation is not approved.");
  const auto preparation = profile.at("preparation");
  // The complete materialization request is local policy. Peer input never
  // chooses a source URL, output path, image or shell command.
  if (cancelled())
    Fail("preparation_cancelled", "Task runtime preparation was cancelled.");
  if (preparation.contains("path"))
    (void)Local(profile, "POST", preparation.at("path"),
                preparation.at("body"));
  if (preparation.contains("start_plane") && !cancelled())
    (void)Local(profile, "POST",
                "/api/v1/planes/" +
                    preparation.at("start_plane").get<std::string>() + "/start",
                Json::object());
  while (!cancelled()) {
    try {
      const auto health =
          Http(profile.at("endpoint").get<std::string>() + "/health", "GET", "",
               100);
      const auto state = Json::parse(health.body, nullptr, false);
      if (health.status_code == 200 &&
          (!state.is_object() || state.value("ready", true)))
        return;
    } catch (const TaskDelegationError &) {
      // A runtime can be temporarily unavailable while materialization runs.
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  Fail("preparation_cancelled", "Task runtime preparation was cancelled.");
}

Json TaskDelegationHttp::Execute(const Json &task, const Json &capability,
                                 const TaskDelegation::Emit &emit,
                                 const TaskDelegation::Cancelled &cancelled) {
  const auto profile = Profile(capability);
  auto body = Input(task, profile);
  if (profile.value("driver", std::string("http")) == "training-workflow")
    return RunTraining(task, profile, body, emit, cancelled);
  auto bytes_to_send = body.dump();
  std::string request_type = "application/json";
  const bool pcm =
      profile.value("request_format", std::string("json")) == "pcm-s16le";
  if (pcm) {
    if (body.size() != 1 || !body.at("audio_base64").is_string())
      Fail("invalid_input", "Use one bounded base64 PCM audio field.");
    const auto audio = naim::DecodeBytesBase64(body.at("audio_base64"));
    if (audio.empty() || audio.size() > Maximum * 2 || audio.size() % 2 != 0)
      Fail("invalid_input", "Use bounded mono signed 16-bit PCM samples.");
    bytes_to_send.assign(audio.begin(), audio.end());
    request_type = "audio/pcm;rate=16000;channels=1;encoding=pcm_s16le";
  }
  HttpResponse response;
  try {
    response = Http(profile.at("endpoint").get<std::string>() +
                        profile.at("path").get<std::string>(),
                    "POST", bytes_to_send,
                    std::max<std::int64_t>(
                        1, task.at("deadline_ms").get<std::int64_t>() - Now()),
                    emit, cancelled, !pcm && body.value("stream", false),
                    request_type);
  } catch (const TaskDelegationError &) {
    // Closing a connection cannot prove that a runtime stopped its work.
    // Keep the reservation until the local operator checks the backend.
    Fail("executor_state_unknown", "The runtime outcome needs reconciliation.");
  }
  if (response.status_code < 200 || response.status_code >= 300)
    Fail("executor_refused", "The runtime refused the task input.");
  const std::vector<unsigned char> bytes(response.body.begin(),
                                         response.body.end());
  return {{"status_code", response.status_code},
          {"body_base64", naim::EncodeBytesBase64(bytes)},
          {"content_type", response.content_type}};
}

Json TaskDelegationHttp::RunTraining(
    const Json &task, const Json &profile, const Json &body,
    const TaskDelegation::Emit &emit,
    const TaskDelegation::Cancelled &cancelled) {
  auto draft_input = body;
  draft_input["output_name"] = task.at("id");
  draft_input.erase("operator_username");
  // The existing receiver-side key allowance and experiment ledger remain the
  // spending authority. A sender cannot extend this local template's budget.
  const double configured =
      profile.at("request_template").value("gpu_budget_hours", 0.0);
  const double remaining =
      std::max<std::int64_t>(0, task.at("deadline_ms").get<std::int64_t>() -
                                    Now()) /
      3600000.0;
  draft_input["gpu_budget_hours"] = std::min(configured, remaining);
  const auto draft =
      Local(profile, "POST", "/api/v1/training/drafts", draft_input)
          .at("draft");
  const auto draft_id = draft.at("id").get<std::string>();
  const auto revision = draft.at("revision").get<int>();
  const auto run_id =
      "wf-" + draft_id.substr(6) + "-r" + std::to_string(revision);
  const auto path = "/api/v1/training/runs/" + run_id;
  bool terminal = false;
  const auto stop = [&] {
    (void)Local(profile, "POST", path + "/stop", Json::object());
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
      const auto run = Local(profile, "GET", path, Json::object()).at("run");
      const auto status = run.value("status", std::string{});
      if (status == "stopped" || status == "failed" || status == "completed")
        return;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    Fail("executor_state_unknown", "The Training stop needs reconciliation.");
  };
  try {
    const auto started =
        Local(profile, "POST", "/api/v1/training/drafts/" + draft_id + "/start",
              {{"revision", revision}});
    if (started.at("run").at("id") != run_id)
      Fail("executor_state_unknown", "The Training run receipt is mismatched.");
    if (!emit({{"run_id", run_id}}))
      Fail("stream_backpressure", "The task progress consumer stopped.");
    std::string previous;
    while (!cancelled()) {
      const auto run = Local(profile, "GET", path, Json::object()).at("run");
      const auto status = run.value("status", std::string{});
      for (const auto &stage : run.value("stages", Json::array()))
        if (stage.contains("resource_wait") || stage.contains("budget_wait"))
          Fail("no_capacity",
               "The computation cannot wait for resources or budget.");
      if (status == "completed" || status == "failed" || status == "stopped") {
        terminal = true;
        if (status != "completed")
          Fail("training_failed",
               "The registered Training workflow did not complete.");
        Json outputs = Json::array();
        for (const auto &stage : run.value("stages", Json::array())) {
          const auto values = stage.value("result", Json::object())
                                  .value("outputs", Json::object());
          if (!values.is_object())
            continue;
          for (const auto &[port, descriptor] : values.items()) {
            Json item = {{"port", port}};
            if (descriptor.is_object())
              for (const auto *field : {"artifact_id", "version_id", "id",
                                        "kind", "sha256", "size_bytes"})
                if (descriptor.contains(field) &&
                    descriptor.at(field).is_primitive())
                  item[field] = descriptor.at(field);
            outputs.push_back(std::move(item));
          }
        }
        return {{"run_id", run_id},
                {"status", status},
                {"outputs", outputs},
                {"completed_stages", run.value("completed_stages", 0)},
                {"total_stages", run.value("total_stages", 0)}};
      }
      const auto summary = Json{{"run_id", run_id}, {"status", status}}.dump();
      if (summary != previous) {
        if (!emit(Json::parse(summary)))
          Fail("stream_backpressure", "The task progress consumer stopped.");
        previous = summary;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    stop();
    terminal = true;
    return {{"run_id", run_id}, {"status", "stopped"}};
  } catch (...) {
    if (!terminal) {
      try {
        stop();
      } catch (...) {
        Fail("executor_state_unknown",
             "The Training outcome needs reconciliation.");
      }
    }
    throw;
  }
}

HttpResponse TaskDelegationHttp::ListTasks(const RoutedRequest &, const Caller &caller) {
  // Owner-scoped journal view. The peer label comes from the approved
  // peer registry, never from the task itself.
  auto tasks = tasks_.List(caller.owner);
  std::map<std::string, std::string> labels;
  for (const auto &entry : tasks_.Peers())
    if (entry.value("active", false))
      labels[entry.at("approval").at("identity")
                 .at("fingerprint")
                 .get<std::string>()] =
          EndpointLabel(entry.at("approval").at("endpoint")
                            .get<std::string>());
  for (auto &task : tasks) {
    const auto peer = task.at("peer").get<std::string>();
    std::string label;
    if (peer == "local") {
      label = "local";
    } else if (!peer.empty()) {
      const auto found = labels.find(peer);
      label = found != labels.end() ? found->second : peer.substr(0, 12);
    }
    task["peer_label"] = label;
    task["delegated"] = !peer.empty() && peer != "local";
  }
  return Reply(200, {{"tasks", tasks}});
}

HttpResponse TaskDelegationHttp::CreateTask(const RoutedRequest &routed, const Caller &caller) {
  const HttpRequest &request = routed.http();
  if (request.mcp_identity && request.mcp_identity->read_only)
    return Reply(403, {{"error", "read_only_principal"}});
  const auto task =
      TaskDelegation::ValidateTask(Json::parse(request.body), Now());
  bool permitted = false;
  for (const auto &profile : Profiles())
    if (profile.at("operation") == task.at("operation") &&
        std::find(profile.at("allowed_user_ids").begin(),
                  profile.at("allowed_user_ids").end(),
                  caller.user_id) !=
            profile.at("allowed_user_ids").end()) {
      (void)Input(task, profile);
      permitted = true;
      break;
    }
  if (!permitted)
    return Reply(403, {{"error", "task_operation_not_granted"}});
  auto state = tasks_.Submit(caller.owner, task);
  if (state.contains("id"))
    state["execution_id"] = state.at("id");
  state["id"] = task.at("id");
  return Reply(state.contains("error") ? 409 : 202, state);
}

HttpResponse TaskDelegationHttp::ReadTask(const RoutedRequest &routed, const Caller &caller) {
  const auto &id = routed.Argument("id");
  const auto &query = routed.http().query_params;
  const auto cursor = query.find("after");
  auto state = tasks_.Read(caller.owner, id,
                           cursor == query.end() ? 0 : std::stoll(cursor->second));
  state["id"] = id;
  return Reply(200, state);
}

HttpResponse TaskDelegationHttp::CancelTask(const RoutedRequest &routed, const Caller &caller) {
  const auto &identity = routed.http().mcp_identity;
  if (identity && identity->read_only)
    return Reply(405, {{"error", "method_not_allowed"}});
  const auto &id = routed.Argument("id");
  auto state = tasks_.Cancel(caller.owner, id);
  state["id"] = id;
  return Reply(200, state);
}

HttpResponse TaskDelegationHttp::ListInterrupted(const RoutedRequest &, const Caller &) {
  return Reply(200, {{"tasks", tasks_.Interrupted()}});
}

HttpResponse TaskDelegationHttp::ConfirmStopped(const RoutedRequest &routed, const Caller &caller) {
  const HttpRequest &request = routed.http();
  const auto body = Json::parse(request.body);
  if (body.at("stopped") != true)
    return Reply(422, {{"error", "backend_stop_confirmation_required"}});
  return Reply(200, tasks_.ConfirmStopped(body.at("peer"),
                                          body.at("execution_id"), caller.owner));
}

HttpResponse TaskDelegationHttp::ReadIdentity(const RoutedRequest &, const Caller &) {
  return Reply(200, tasks_.Identity());
}

HttpResponse TaskDelegationHttp::ListPeers(const RoutedRequest &, const Caller &) {
  return Reply(200, {{"peers", tasks_.Peers()}});
}

HttpResponse TaskDelegationHttp::ApprovePeer(const RoutedRequest &routed, const Caller &) {
  const HttpRequest &request = routed.http();
  auto approval = Json::parse(request.body);
  approval["endpoint"] =
      TrainingControllerEndpoint(approval.at("endpoint"));
  return Reply(201, tasks_.Approve(approval));
}

HttpResponse TaskDelegationHttp::RevokePeer(const RoutedRequest &routed, const Caller &) {
  tasks_.Revoke(routed.Argument("id"));
  return Reply(200, {{"revoked", true}});
}

HttpResponse TaskDelegationHttp::ListExecutors(const RoutedRequest &, const Caller &) {
  auto left_out = Json::array();
  Json body = {{"executors", Profiles(&left_out)}};
  if (!left_out.empty())
    body["left_out"] = left_out;
  return Reply(200, body);
}

HttpResponse TaskDelegationHttp::SetExecutors(const RoutedRequest &routed, const Caller &) {
  const HttpRequest &request = routed.http();
  const auto profiles = Json::parse(request.body);
  if (!profiles.is_array() || profiles.size() > 32 ||
      request.body.size() > 256 * 1024)
    return Reply(422, {{"error", "bounded_executor_list_required"}});
  std::set<std::pair<std::string, std::string>> distinct;
  std::map<std::string, Json> resources;
  for (const auto &profile : profiles) {
    CheckedProfile(profile);
    if (!distinct.emplace(profile.at("runtime"), profile.at("operation"))
             .second)
      return Reply(422, {{"error", "duplicate_executor_profile"}});
    const auto runtime = profile.at("runtime").get<std::string>();
    const Json limits = {profile.at("slots"), profile.at("memory_bytes"),
                         profile.at("backend"), profile.at("platform")};
    if (resources.contains(runtime) && resources.at(runtime) != limits)
      return Reply(422, {{"error", "shared_runtime_limits_must_match"}});
    resources[runtime] = limits;
  }
  ControllerStore(database_).UpsertControllerSetting(ProfilesKey, profiles.dump());
  return Reply(200, {{"updated", true}});
}

std::optional<HttpResponse>
TaskDelegationHttp::Handle(const RoutedRequest &routed) {
  static const RouteActions<bool> exchange{{"peer.delegation", true}};
  static const RouteActions<bool> task{{"delegation.tasks.read", true}};
  static const RouteActions<Action> user_actions{
      {"delegation.tasks.list", &TaskDelegationHttp::ListTasks},
      {"delegation.tasks.create", &TaskDelegationHttp::CreateTask},
      {"delegation.tasks.read", &TaskDelegationHttp::ReadTask},
      {"delegation.tasks.cancel", &TaskDelegationHttp::CancelTask},
  };
  static const RouteActions<Action> admin_actions{
      {"delegation.interrupted", &TaskDelegationHttp::ListInterrupted},
      {"delegation.confirm-stopped", &TaskDelegationHttp::ConfirmStopped},
      {"delegation.identity", &TaskDelegationHttp::ReadIdentity},
      {"delegation.peers.list", &TaskDelegationHttp::ListPeers},
      {"delegation.peers.approve", &TaskDelegationHttp::ApprovePeer},
      {"delegation.peers.revoke", &TaskDelegationHttp::RevokePeer},
      {"delegation.executors.list", &TaskDelegationHttp::ListExecutors},
      {"delegation.executors.set", &TaskDelegationHttp::SetExecutors},
  };
  if (!exchange.HasPath(routed) && !user_actions.HasPath(routed) &&
      !admin_actions.HasPath(routed))
    return std::nullopt;
  const HttpRequest &request = routed.http();
  try {
    if (request.body.size() > 6 * 1024 * 1024)
      return Reply(413, {{"error", "message_too_large"}});
    if (exchange.HasPath(routed)) {
      if (request.method != "POST")
        return Reply(405, {{"error", "method_not_allowed"}});
      try {
        return Reply(200, tasks_.Receive(Json::parse(request.body)));
      } catch (const std::exception &) {
        return Reply(403, {{"error", "approved_signed_peer_required"}});
      }
    }
    ControllerStore store(database_);
    const auto principal =
        AuthSupportService().AuthenticateControllerUserSession(store, naim::controller::AuthRequestCredentials::From(request));
    if (!principal)
      return Reply(401, {{"error", "authentication_required"}});
    const Caller caller{
        principal->first.id,
        "user-" + std::to_string(principal->first.id) +
            (request.mcp_identity
                 ? ":key-" + naim::ComputeSha256Hex(request.mcp_identity->key_id)
                 : "")};
    if (request.method != "GET" && request.method != "HEAD") {
      const auto origin = request.headers.find("origin");
      if (origin != request.headers.end() &&
          origin->second != naim::controller::HttpRequestReader::WebAuthnOrigin(request))
        return Reply(403, {{"error", "same_origin_required"}});
      const auto content = request.headers.find("content-type");
      if (content == request.headers.end() ||
          !content->second.starts_with("application/json"))
        return Reply(415, {{"error", "json_required"}});
    }
    if (const auto *action = user_actions.Find(routed))
      return (this->**action)(routed, caller);
    if (task.HasPath(routed))
      return Reply(405, {{"error", "method_not_allowed"}});
    if (principal->first.role != "admin" || request.mcp_identity)
      return Reply(403, {{"error", "administrator_session_required"}});
    if (const auto *action = admin_actions.Find(routed))
      return (this->**action)(routed, caller);
    return Reply(405, {{"error", "method_not_allowed"}});
  } catch (const TaskDelegationError &error) {
    return Reply(
        error.code() == "no_capacity"      ? 503
        : error.code() == "task_not_found" ? 404
                                           : 409,
        {{"error", {{"code", error.code()}, {"message", error.what()}}}});
  } catch (const Json::exception &) {
    return Reply(422, {{"error", "invalid_task_contract"}});
  } catch (const std::invalid_argument &) {
    return Reply(422, {{"error", "invalid_task_parameters"}});
  } catch (const std::exception &) {
    return Reply(503, {{"error", "task_service_unavailable"}});
  }
}

} // namespace naim::controller

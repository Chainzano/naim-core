#include "naim/control/host/runtime_proxy_queue.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <thread>
#include <utility>
#include <vector>

#include "naim/control/host/chunked_answer.h"
#include "naim/http/scoped_interaction_client_cancellation.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr auto kPollInterval = std::chrono::milliseconds(50);

}  // namespace

RuntimeProxyQueue::RuntimeProxyQueue(std::string db_path) : db_path_(std::move(db_path)) {}

RuntimeResult RuntimeProxyQueue::Send(const RuntimeProxyRequest& request) const {
  if (db_path_.empty()) {
    return MissingRoute(request);
  }
  if (auto refusal = Refusal(request)) {
    return *std::move(refusal);
  }
  naim::ControllerStore store(db_path_);
  store.Initialize();
  return Send(store, request);
}

RuntimeResult RuntimeProxyQueue::Send(naim::ControllerStore& store,
                                      const RuntimeProxyRequest& request) {
  if (auto refusal = Refusal(request)) {
    return *std::move(refusal);
  }
  const auto assignment_id = Enqueue(store, request, false);
  if (!assignment_id.has_value()) {
    return Failure(request, ServiceOutcome::InternalError, "queue_failed",
                   "failed to queue hostd " + request.subject + " proxy assignment");
  }
  return Wait(store, request, *assignment_id);
}

std::optional<RuntimeResult> RuntimeProxyQueue::Refusal(const RuntimeProxyRequest& request) {
  if (request.target.node_name.empty()) {
    return MissingRoute(request);
  }
  if (!IsNodeLocal(request.target.host)) {
    return Failure(request, ServiceOutcome::UpstreamFailure, "target_rejected",
                   "hostd " + request.subject + " proxy only accepts node-local loopback targets");
  }
  return std::nullopt;
}

RuntimeResult RuntimeProxyQueue::MissingRoute(const RuntimeProxyRequest& request) {
  return Failure(request, ServiceOutcome::UpstreamFailure, "route_missing",
                 request.subject + " target requires hostd proxy routing but has no node binding");
}

std::optional<int> RuntimeProxyQueue::Enqueue(naim::ControllerStore& store,
                                              const RuntimeProxyRequest& request, bool stream) {
  json payload{{"target_host", request.target.host},
               {"target_port", request.target.port},
               {"method", request.method},
               {"path", request.path},
               {"headers", json::array()},
               {"request_id", request.request_id},
               {"policy", request.policy}};
  for (const auto& [key, value] : request.headers) {
    payload["headers"].push_back(json::array({key, value}));
  }
  if (request.binary_body) {
    payload["body_base64"] = request.body.empty()
                                 ? std::string{}
                                 : naim::EncodeBytesBase64(std::vector<unsigned char>(
                                       request.body.begin(), request.body.end()));
  } else {
    payload["body"] = request.body;
  }
  if (!request.plane_name.empty()) {
    payload["plane_name"] = request.plane_name;
  }
  if (stream) {
    payload["stream"] = true;
  }
  naim::HostAssignment assignment;
  assignment.node_name = request.target.node_name;
  assignment.plane_name = "runtime-http-proxy:" + request.queue_name + ":" + request.request_id;
  assignment.max_attempts = 1;
  assignment.assignment_type = "runtime-http-proxy";
  assignment.desired_state_json = payload.dump();
  if (!stream) {
    assignment.status_message = "proxy " + request.subject + " HTTP request";
  }
  store.EnqueueHostAssignments({assignment},
                               request.superseded_message.empty()
                                   ? "superseded " + request.subject + " proxy request"
                                   : request.superseded_message);
  const auto queued =
      store.LoadHostAssignments(assignment.node_name, std::nullopt, assignment.plane_name);
  return queued.empty() ? std::nullopt : std::optional<int>(queued.back().id);
}

bool RuntimeProxyQueue::IsNodeLocal(const std::string& host) {
  return host == "127.0.0.1" || host == "localhost" || host == "::1";
}

RuntimeResult RuntimeProxyQueue::Wait(naim::ControllerStore& store,
                                      const RuntimeProxyRequest& request, int assignment_id) {
  const auto started_at = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() - started_at < request.timeout) {
    try {
      ScopedInteractionClientCancellation::Check();
    } catch (const std::exception&) {
      store.AbandonProxyAssignment(assignment_id,
                                   "superseded after the caller of " + request.subject + " left");
      throw;
    }
    const auto current = store.LoadHostAssignment(assignment_id);
    if (!current.has_value()) {
      return Failure(request, ServiceOutcome::InternalError, "assignment_missing",
                     "hostd " + request.subject + " proxy assignment disappeared");
    }
    if (current->status == naim::HostAssignmentStatus::Applied) {
      auto result = ReadAnswer(request, current->progress_json);
      store.CompactCompletedProxyAssignmentPayload(assignment_id);
      return result;
    }
    if (current->status == naim::HostAssignmentStatus::Failed) {
      store.CompactCompletedProxyAssignmentPayload(assignment_id);
      return Failure(request, ServiceOutcome::UpstreamFailure, "failed",
                     current->status_message.empty()
                         ? "hostd " + request.subject + " proxy request failed"
                         : current->status_message);
    }
    std::this_thread::sleep_for(kPollInterval);
  }
  store.AbandonProxyAssignment(assignment_id,
                               "superseded after " + request.subject + " proxy timeout");
  return Failure(request, ServiceOutcome::UpstreamTimeout, "timeout",
                 "timed out waiting for hostd " + request.subject + " proxy response");
}

RuntimeResult RuntimeProxyQueue::ReadAnswer(const RuntimeProxyRequest& request,
                                            const std::string& progress_json) {
  const auto progress = json::parse(progress_json, nullptr, false);
  if (!progress.is_object() || !progress.contains("response") ||
      !progress.at("response").is_object()) {
    return Failure(request, ServiceOutcome::UpstreamFailure, "response_missing",
                   "hostd " + request.subject + " proxy did not return an upstream response");
  }
  const auto& payload = progress.at("response");
  HttpResponse answer;
  answer.status_code = payload.value("status_code", 502);
  answer.content_type = payload.value("content_type", std::string("application/json"));
  answer.body = payload.value("body", std::string{});
  if (payload.contains("headers") && payload.at("headers").is_object()) {
    for (const auto& [key, value] : payload.at("headers").items()) {
      if (value.is_string()) {
        answer.headers[key] = value.get<std::string>();
      }
    }
  }
  if (!answer.content_type.empty()) {
    answer.headers["Content-Type"] = answer.content_type;
  }
  if (request.decode_chunks) {
    ChunkedAnswer::Decode(answer);
  }
  return RuntimeResult::Answer(std::move(answer));
}

RuntimeResult RuntimeProxyQueue::Failure(const RuntimeProxyRequest& request, ServiceOutcome outcome,
                                         const std::string& reason, const std::string& message) {
  auto code = request.subject + "_proxy_" + reason;
  std::ranges::replace(code, ' ', '_');
  return RuntimeResult::Local(
      ServiceResult{outcome, json{{"status", "error"}, {"code", code}, {"message", message}}},
      reason == "route_missing" || reason == "target_rejected");
}

}  // namespace naim::controller

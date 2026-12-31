#include <chrono>
#include <exception>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "naim/core/platform_compat.h"
#include "naim/host/app/hostd_runtime_http_proxy.h"
#include "naim/host/state_apply/hostd_assignment_service.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string Chunk(const std::string& data) {
  std::ostringstream stream;
  stream << std::hex << data.size() << "\r\n" << data << "\r\n";
  return stream.str();
}

void TestChunkedRuntimeResponseIsDecoded() {
  const std::string first_frame =
      "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"}}]}\n\n";
  const std::string done_frame = "data: [DONE]\n\n";
  const std::string response_text =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/event-stream\r\n"
      "Transfer-Encoding: chunked\r\n"
      "Connection: close\r\n"
      "\r\n"
      + Chunk(first_frame) + Chunk(done_frame) + "0\r\n\r\n";

  const auto response =
      naim::hostd::HostdRuntimeHttpProxy::ParseHttpResponse(response_text);

  Expect(response.status_code == 200, "status should be preserved");
  Expect(
      response.content_type == "text/event-stream",
      "content type should be preserved");
  Expect(
      response.body == first_frame + done_frame,
      "chunk framing should be removed from SSE body");
  Expect(
      response.headers.find("transfer-encoding") == response.headers.end(),
      "decoded proxy response should not retain transfer-encoding");
}

void TestKnowledgeVaultPolicyAllowsDeleteRoutes() {
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::KnowledgeVault,
          "DELETE",
          "/v1/blocks/kv-delete-test"),
      "knowledge vault proxy should allow block delete routes");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::KnowledgeVault,
          "DELETE",
          "/v1/relations/rel-delete-test"),
      "knowledge vault proxy should allow relation delete routes");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::KnowledgeVault,
          "DELETE",
          "/v1/sources/source-delete-test"),
      "knowledge vault proxy should allow source delete routes");
}

void TestSkillsPolicyAllowsSyncRoute() {
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::Skills,
          "POST",
          "/v1/sync"),
      "skills proxy should allow explicit sync route");
  const auto allowed = [](const char* method, const char* path) {
    return naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
        naim::hostd::HostdRuntimeProxyPolicy::Skills, method, path);
  };
  Expect(allowed("GET", "/v1/skills") && allowed("GET", "/v1/skills/csv-report") &&
             allowed("POST", "/v1/skills/resolve"),
         "skills proxy should allow reads and resolve");
  Expect(!allowed("POST", "/v1/skills") && !allowed("PUT", "/v1/skills/csv-report") &&
             !allowed("PATCH", "/v1/skills/csv-report") &&
             !allowed("DELETE", "/v1/skills/csv-report"),
         "skills proxy should refuse writes; the replica changes only by sync");
}

void TestVoicePolicyAllowsTranscriptionRoutes() {
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::Voice,
          "GET",
          "/health"),
      "voice proxy should allow health route");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::Voice,
          "POST",
          "/v1/transcribe"),
      "voice proxy should allow v1 transcription route");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::Voice,
          "POST",
          "/v1/transcribe/pcm"),
      "voice proxy should allow raw PCM transcription");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::Voice,
          "POST",
          "/api/asr/transcribe"),
      "voice proxy should allow ASR transcription route");
}

void TestVoiceMakerPolicyAllowsSynthesisRoutes() {
  Expect(naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
      naim::hostd::HostdRuntimeProxyPolicy::VoiceMaker, "POST", "/v1/audio/alignment"),
      "voice maker proxy should retain the existing phoneme alignment route");
  Expect(!naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
      naim::hostd::HostdRuntimeProxyPolicy::VoiceMaker, "POST", "/v1/audio/alignment/other"),
      "voice alignment must not become a generic subpath proxy");

  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::VoiceMaker,
          "GET",
          "/v1/status"),
      "voice maker proxy should allow status reads");
  Expect(
      !naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::VoiceMaker,
          "POST",
          "/v1/synthesize"),
      "voice maker proxy should reject the legacy Base64 synthesis route");
  Expect(
      !naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::VoiceMaker,
          "POST",
          "/v1/synthesize/stream"),
      "voice maker proxy should reject the legacy Base64 stream route");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::VoiceMaker,
          "POST",
          "/v1/audio/speech"),
      "voice maker proxy should allow OpenAI-compatible speech synthesis");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::VoiceMaker,
          "GET",
          "/v1/audio/voices"),
      "voice maker proxy should allow voice profile discovery");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::VoiceMaker,
          "POST",
          "/v1/audio/voices"),
      "voice maker proxy should allow authorized voice profile management");
  Expect(
      !naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::VoiceMaker,
          "POST",
          "/v1/unknown"),
      "voice maker proxy should reject unknown write routes");
}

void TestAppPolicyAllowsMaglevDiscoveryRoutes() {
  using Proxy = naim::hostd::HostdRuntimeHttpProxy;
  constexpr auto app = naim::hostd::HostdRuntimeProxyPolicy::App;
  Expect(Proxy::IsAllowedProxyPath(app, "POST", "/v1/images/generations"),
         "Image generation must reach the application");
  Expect(!Proxy::IsAllowedProxyPath(app, "GET", "/v1/images/generations") &&
             !Proxy::IsAllowedProxyPath(app, "POST", "/v1/images/generations/extra") &&
             !Proxy::IsAllowedProxyPath(app, "POST", "/v1/images/generations?extra"),
         "Only the exact image generation operation is available");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::App,
          "GET",
          "/health"),
      "app proxy should allow health route");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::App,
          "GET",
          "/v1/discovery/nodes"),
      "app proxy should allow Maglev discovery node reads");
  Expect(
      naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::App,
          "POST",
          "/v1/discovery/announce"),
      "app proxy should allow Maglev discovery announcements");
  Expect(
      !naim::hostd::HostdRuntimeHttpProxy::IsAllowedProxyPath(
          naim::hostd::HostdRuntimeProxyPolicy::App,
          "POST",
          "/v1/chat/completions"),
      "app proxy should not inherit generic model chat routes");
}

void TestFailedSynchronousProxyIsNotRetried() {
  naim::HostAssignment proxy_assignment;
  proxy_assignment.assignment_type = "runtime-http-proxy";
  proxy_assignment.attempt_count = 1;
  proxy_assignment.max_attempts = 3;
  Expect(
      !naim::hostd::HostdAssignmentService::ShouldRetryFailedAssignment(
          proxy_assignment),
      "failed synchronous proxy assignment must not block newer requests");
  Expect(
      !naim::hostd::HostdAssignmentService::ShouldReportFailedObservation(
          proxy_assignment),
      "failed synchronous proxy must not poison the host observation");

  naim::HostAssignment state_assignment;
  state_assignment.assignment_type = "apply-node-state";
  state_assignment.attempt_count = 1;
  state_assignment.max_attempts = 3;
  Expect(
      naim::hostd::HostdAssignmentService::ShouldRetryFailedAssignment(
          state_assignment),
      "durable state assignment should preserve its retry policy");
  Expect(
      naim::hostd::HostdAssignmentService::ShouldReportFailedObservation(
          state_assignment),
      "durable state failure should remain visible in host observations");
}

void TestRuntimeProxyDrainPolicy() {
  naim::HostAssignment proxy_assignment;
  proxy_assignment.assignment_type = "runtime-http-proxy";
  Expect(
      naim::hostd::HostdAssignmentService::ShouldDrainAfterAssignment(
          proxy_assignment),
      "runtime proxy assignment should continue the bounded drain");
  Expect(
      naim::hostd::HostdAssignmentService::RuntimeProxyDrainLimit() == 32,
      "runtime proxy drain should have a fixed safety limit");

  naim::HostAssignment state_assignment;
  state_assignment.assignment_type = "apply-node-state";
  Expect(
      !naim::hostd::HostdAssignmentService::ShouldDrainAfterAssignment(
          state_assignment),
      "state-changing assignment should stop the runtime proxy drain");
}

void TestOfficePolicyUsesTheAppliedToken() {
  using naim::hostd::HostdRuntimeHttpProxy;
  using naim::hostd::HostdRuntimeProxyPolicy;
  const auto allowed = [](const std::string& method, const std::string& path) {
    return HostdRuntimeHttpProxy::IsAllowedProxyPath(HostdRuntimeProxyPolicy::Office, method,
                                                     path);
  };
  Expect(allowed("GET", "/health") && allowed("GET", "/v1/office") &&
             allowed("GET", "/v1/office/events?after=3&wait_ms=20000") &&
             allowed("POST", "/v1/office/goals") && allowed("POST", "/v1/office/approvals/4"),
         "office policy must allow health and the office API");
  Expect(!allowed("DELETE", "/v1/office/goals/1") && !allowed("GET", "/v1/officer") &&
             !allowed("POST", "/v1/run") && !allowed("POST", "/health"),
         "office policy must allow only GET and POST on the office API");

  naim::DesiredState applied;
  naim::InstanceSpec runner;
  runner.role = naim::InstanceRole::SkillRunner;
  runner.environment["NAIM_SKILL_RUNNER_TOKEN"] = "runner-token";
  naim::InstanceSpec office;
  office.role = naim::InstanceRole::Office;
  office.environment["NAIM_PLANE_RUNTIME_TOKEN"] = "office-token";
  applied.instances = {runner, office};
  const auto headers = HostdRuntimeHttpProxy::WithPlaneRuntimeToken(
      {{"Authorization", "Bearer caller-token"}}, applied, naim::InstanceRole::Office);
  Expect(headers.size() == 1 && headers.at("Authorization") == "Bearer office-token",
         "hostd must send the applied office token to the office");
}

void TestSkillRunnerPolicyUsesTheAppliedToken() {
  using naim::hostd::HostdRuntimeHttpProxy;
  using naim::hostd::HostdRuntimeProxyPolicy;
  const auto allowed = [](const std::string& method, const std::string& path) {
    return HostdRuntimeHttpProxy::IsAllowedProxyPath(
        HostdRuntimeProxyPolicy::SkillRunner, method, path);
  };
  Expect(allowed("GET", "/v1/health") && allowed("POST", "/v1/run") &&
             allowed("POST", "/v1/check") && allowed("POST", "/v1/test"),
         "skill-runner policy must allow health, run and the review calls");
  Expect(!allowed("GET", "/v1/run") && !allowed("GET", "/v1/check") &&
             !allowed("POST", "/v1/health") && !allowed("POST", "/v1/sync"),
         "skill-runner policy must allow only health, run, check and test");
  bool rejected = false;
  try {
    HostdRuntimeHttpProxy("").Send("127.0.0.1", 1, "POST", "/v1/run",
                                 std::string(8 * 1024 * 1024 + 1, 'x'), {},
                                 HostdRuntimeProxyPolicy::SkillRunner);
  } catch (const std::runtime_error& error) {
    rejected = std::string(error.what()).find("byte limit") != std::string::npos;
  }
  Expect(rejected, "skill-runner policy must refuse a body over 8 MiB");

  naim::DesiredState applied;
  applied.plane_name = "alpha";
  naim::InstanceSpec runner;
  runner.name = "skill-runner-alpha";
  runner.role = naim::InstanceRole::SkillRunner;
  runner.environment["NAIM_SKILL_RUNNER_TOKEN"] = "synthetic-plane-runtime-token";
  applied.instances.push_back(runner);
  const auto headers = HostdRuntimeHttpProxy::WithPlaneRuntimeToken(
      {{"authorization", "Bearer caller-token"}, {"Content-Type", "application/json"}},
      applied, naim::InstanceRole::SkillRunner);
  Expect(headers.size() == 2 &&
             headers.at("Authorization") == "Bearer synthetic-plane-runtime-token" &&
             headers.count("authorization") == 0,
         "hostd must replace the caller Authorization with the applied runner token");
  for (const auto& local_state :
       {std::optional<naim::DesiredState>(), std::optional<naim::DesiredState>(naim::DesiredState{})}) {
    bool refused = false;
    try {
      HostdRuntimeHttpProxy::WithPlaneRuntimeToken({}, local_state,
                                                   naim::InstanceRole::SkillRunner);
    } catch (const std::runtime_error&) {
      refused = true;
    }
    Expect(refused, "hostd must refuse a skill-runner request without an applied token");
  }

  naim::platform::EnsureSocketsInitialized();
  const auto listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  Expect(naim::platform::IsSocketValid(listener), "skill-runner listener failed");
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Expect(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0,
         "skill-runner listener bind failed");
#if defined(_WIN32)
  int length = sizeof(address);
#else
  socklen_t length = sizeof(address);
#endif
  Expect(getsockname(listener, reinterpret_cast<sockaddr *>(&address), &length) == 0,
         "skill-runner listener port missing");
  Expect(listen(listener, 1) == 0, "skill-runner listener start failed");
  std::string received;
  std::thread server([listener, &received]() {
    const auto client = accept(listener, nullptr, nullptr);
    if (naim::platform::IsSocketValid(client)) {
      char request[4096]{};
      const auto count = recv(client, request, sizeof(request), 0);
      if (count > 0) received.assign(request, static_cast<std::size_t>(count));
      const std::string response =
          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
          "Content-Length: 2\r\nConnection: close\r\n\r\n{}";
      send(client, response.data(), response.size(), 0);
      naim::platform::CloseSocket(client);
    }
    naim::platform::CloseSocket(listener);
  });
  std::exception_ptr failure;
  try {
    const auto response = HostdRuntimeHttpProxy("").Send(
        "127.0.0.1", ntohs(address.sin_port), "GET", "/v1/health", "", headers,
        HostdRuntimeProxyPolicy::SkillRunner);
    Expect(response.status_code == 200, "skill-runner response was not forwarded");
  } catch (...) {
    failure = std::current_exception();
  }
  server.join();
  if (failure) std::rethrow_exception(failure);
  Expect(received.find("Authorization: Bearer synthetic-plane-runtime-token\r\n") !=
             std::string::npos,
         "skill-runner policy must send the applied runner token");
}

void TestWebGatewayWaitsBeyondThirtySeconds() {
  naim::platform::EnsureSocketsInitialized();
  const auto listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  Expect(naim::platform::IsSocketValid(listener), "webgateway listener failed");
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Expect(bind(listener, reinterpret_cast<sockaddr *>(&address),
              sizeof(address)) == 0,
         "webgateway listener bind failed");
#if defined(_WIN32)
  int length = sizeof(address);
#else
  socklen_t length = sizeof(address);
#endif
  Expect(getsockname(listener, reinterpret_cast<sockaddr *>(&address),
                     &length) == 0,
         "webgateway listener port missing");
  Expect(listen(listener, 1) == 0, "webgateway listener start failed");
  std::thread server([listener]() {
    const auto client = accept(listener, nullptr, nullptr);
    if (naim::platform::IsSocketValid(client)) {
      char request[4096]{};
      recv(client, request, sizeof(request), 0);
      std::this_thread::sleep_for(std::chrono::seconds(31));
      const std::string response =
          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
          "Content-Length: 2\r\nConnection: close\r\n\r\n{}";
#if defined(MSG_NOSIGNAL)
      constexpr int flags = MSG_NOSIGNAL;
#else
      constexpr int flags = 0;
#endif
      send(client, response.data(), response.size(), flags);
      naim::platform::CloseSocket(client);
    }
    naim::platform::CloseSocket(listener);
  });
  std::exception_ptr failure;
  try {
    const auto response = naim::hostd::HostdRuntimeHttpProxy("").Send(
        "127.0.0.1", ntohs(address.sin_port), "POST", "/v1/webgateway/resolve", "{}", {},
        naim::hostd::HostdRuntimeProxyPolicy::WebGateway);
    Expect(response.status_code == 200 && response.body == "{}",
           "slow webgateway response was lost");
  } catch (...) {
    failure = std::current_exception();
  }
  server.join();
  if (failure)
    std::rethrow_exception(failure);
}

void TestRuntimeFailureEventHasRequestScope() {
  naim::HostAssignment assignment;
  assignment.assignment_type = "runtime-http-proxy";
  assignment.node_name = "store01";
  assignment.desired_state_json =
      nlohmann::json{{"policy", "webgateway"},
                     {"method", "POST"},
                     {"path", "/v1/webgateway/resolve?secret=query-value"},
                     {"headers", {{"Authorization", "private-key"}}},
                     {"body", "private-request-body"}}
          .dump();
  using Service = naim::hostd::HostdAssignmentService;
  Expect(Service::FailureEventCategory(assignment) == "runtime-request",
         "request failure was classified as a host failure");
  const auto message =
      Service::FailureEventMessage(assignment, "response timed out");
  Expect(message.find(
             "webgateway request POST /v1/webgateway/resolve on store01") !=
             std::string::npos,
         "request failure omitted the service, route or node");
  Expect(message.find("private") == std::string::npos &&
             message.find("secret") == std::string::npos,
         "request failure exposed headers, body or query parameters");
  assignment.desired_state_json = "invalid";
  Expect(Service::FailureEventMessage(assignment, "invalid payload")
                 .find("invalid payload") != std::string::npos,
         "invalid request payload lost its failure event");
  assignment.desired_state_json = R"({"policy":null,"path":17,"method":[]})";
  Expect(Service::FailureEventMessage(assignment, "invalid fields").find("invalid fields") != std::string::npos,
         "invalid request fields prevented failure reporting");
  std::string not_applied;
  try {
    naim::hostd::HostdRuntimeHttpProxy::WithPlaneRuntimeToken(
        {}, std::nullopt, naim::InstanceRole::Office);
  } catch (const std::exception& error) {
    not_applied = error.what();
  }
  Expect(Service::FailureEventSeverity(assignment, not_applied) == "warning",
         "a request to a service that is not applied was an error: " + not_applied);
  Expect(Service::FailureEventSeverity(assignment, "failed to connect") == "error",
         "a failed request to an applied service was not an error");
  assignment.assignment_type = "apply-node-state";
  Expect(Service::FailureEventSeverity(assignment, not_applied) == "error",
         "a failed host assignment was not an error");
  Expect(Service::FailureEventCategory(assignment) == "host-assignment" &&
             Service::FailureEventMessage(assignment, "deployment failed") ==
                 "deployment failed",
         "durable assignment failure changed scope");
}

}  // namespace

int hostd_runtime_http_proxy_tests() {
  TestChunkedRuntimeResponseIsDecoded();
  TestKnowledgeVaultPolicyAllowsDeleteRoutes();
  TestSkillsPolicyAllowsSyncRoute();
  TestVoicePolicyAllowsTranscriptionRoutes();
  TestVoiceMakerPolicyAllowsSynthesisRoutes();
  TestAppPolicyAllowsMaglevDiscoveryRoutes();
  TestFailedSynchronousProxyIsNotRetried();
  TestRuntimeProxyDrainPolicy();
  TestWebGatewayWaitsBeyondThirtySeconds();
  TestSkillRunnerPolicyUsesTheAppliedToken();
  TestOfficePolicyUsesTheAppliedToken();
  TestRuntimeFailureEventHasRequestScope();
  std::cout << "hostd runtime HTTP proxy tests passed\n";
  return 0;
}

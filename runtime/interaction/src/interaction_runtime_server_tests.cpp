#include <chrono>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

#include <nlohmann/json.hpp>

#include "http/controller_http_transport.h"
#include "http/scoped_interaction_client_cancellation.h"
#include "interaction/interaction_types.h"
#include "naim/core/platform_compat.h"

#define private public
#include "interaction/interaction_runtime_server.h"
#undef private

#include "interaction/interaction_completion_policy_support.h"
#include "interaction/interaction_payload_builder.h"
#include "interaction/interaction_runtime_request_codec.h"
#include "interaction/tool_disclosure_service.h"
#include "naim/state/state_json.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class TempDir final {
 public:
  TempDir() {
    path_ = std::filesystem::temp_directory_path() /
            ("naim-interaction-runtime-tests-" + std::to_string(getpid()) + "-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directories(path_);
  }

  ~TempDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  const std::filesystem::path& path() const {
    return path_;
  }

 private:
  std::filesystem::path path_;
};

class SsePathCaptureServer final {
 public:
  SsePathCaptureServer() {
    naim::platform::EnsureSocketsInitialized();
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (!naim::platform::IsSocketValid(listen_fd_)) {
      throw std::runtime_error("failed to create SSE capture server socket");
    }

    int yes = 1;
#if defined(_WIN32)
    setsockopt(
        listen_fd_,
        SOL_SOCKET,
        SO_REUSEADDR,
        reinterpret_cast<const char*>(&yes),
        sizeof(yes));
#else
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      const auto error = naim::platform::LastSocketErrorMessage();
      naim::platform::CloseSocket(listen_fd_);
      throw std::runtime_error("failed to bind SSE capture server: " + error);
    }
    if (listen(listen_fd_, 1) != 0) {
      const auto error = naim::platform::LastSocketErrorMessage();
      naim::platform::CloseSocket(listen_fd_);
      throw std::runtime_error("failed to listen SSE capture server: " + error);
    }

    sockaddr_in bound_addr{};
    socklen_t bound_size = sizeof(bound_addr);
    if (getsockname(
            listen_fd_,
            reinterpret_cast<sockaddr*>(&bound_addr),
            &bound_size) != 0) {
      const auto error = naim::platform::LastSocketErrorMessage();
      naim::platform::CloseSocket(listen_fd_);
      throw std::runtime_error("failed to inspect SSE capture server: " + error);
    }
    port_ = ntohs(bound_addr.sin_port);
    thread_ = std::thread([this]() { Serve(); });
  }

  ~SsePathCaptureServer() {
    stop_requested_.store(true);
    if (port_ > 0) {
      const auto wake_fd = socket(AF_INET, SOCK_STREAM, 0);
      if (naim::platform::IsSocketValid(wake_fd)) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port_));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)connect(wake_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        naim::platform::CloseSocket(wake_fd);
      }
    }
    if (naim::platform::IsSocketValid(listen_fd_)) {
      naim::platform::CloseSocket(listen_fd_);
    }
    Wait();
  }

  int port() const { return port_; }
  void Wait() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }
  std::string request_line() const { return request_line_; }
  std::string request_body() const { return request_body_; }

private:
  void Serve() {
    sockaddr_in client_addr{};
    socklen_t client_size = sizeof(client_addr);
    const auto client_fd =
        accept(listen_fd_, reinterpret_cast<sockaddr*>(&client_addr), &client_size);
    if (!naim::platform::IsSocketValid(client_fd)) {
      return;
    }
    if (stop_requested_.load()) {
      naim::platform::CloseSocket(client_fd);
      return;
    }

    char buffer[4096];
    std::string request;
    std::size_t expected = 0;
    for (;;) {
      const auto count = recv(client_fd, buffer, sizeof(buffer), 0);
      if (count <= 0)
        break;
      request.append(buffer, static_cast<std::size_t>(count));
      const auto end = request.find("\r\n\r\n");
      if (end != std::string::npos && expected == 0) {
        const auto length =
            FindHttpHeaderValue(request.substr(0, end), "content-length");
        expected = end + 4 + (length ? std::stoull(*length) : 0);
      }
      if (expected && request.size() >= expected)
        break;
    }
    const auto end = request.find("\r\n\r\n");
    if (end != std::string::npos)
      request_body_ = request.substr(end + 4);
    const std::size_t line_end = request.find("\r\n");
    request_line_ = request.substr(0, line_end == std::string::npos ? request.size() : line_end);

    const std::string body =
        "data: {\"choices\":[{\"delta\":{\"content\":\"OK\"}}]}\n\n"
        "data: [DONE]\n\n";
    std::ostringstream response;
    response << "HTTP/1.1 200 OK\r\n";
    response << "Content-Type: text/event-stream\r\n";
    response << "Content-Length: " << body.size() << "\r\n";
    response << "Connection: close\r\n\r\n";
    response << body;
    const std::string serialized = response.str();
    const char* data = serialized.c_str();
    std::size_t remaining = serialized.size();
    while (remaining > 0) {
      const auto written = send(client_fd, data, remaining, 0);
      if (written <= 0) {
        break;
      }
      data += written;
      remaining -= static_cast<std::size_t>(written);
    }
    naim::platform::CloseSocket(client_fd);
  }

  naim::platform::SocketHandle listen_fd_ = naim::platform::kInvalidSocket;
  int port_ = 0;
  std::atomic<bool> stop_requested_{false};
  std::thread thread_;
  std::string request_line_, request_body_;
};

class SkillsRuntimeMockServer final {
 public:
  SkillsRuntimeMockServer() {
    naim::platform::EnsureSocketsInitialized();
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (!naim::platform::IsSocketValid(listen_fd_)) {
      throw std::runtime_error("failed to create skills mock server socket");
    }

    int yes = 1;
#if defined(_WIN32)
    setsockopt(
        listen_fd_,
        SOL_SOCKET,
        SO_REUSEADDR,
        reinterpret_cast<const char*>(&yes),
        sizeof(yes));
#else
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(0);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      const auto error = naim::platform::LastSocketErrorMessage();
      naim::platform::CloseSocket(listen_fd_);
      throw std::runtime_error("failed to bind skills mock server: " + error);
    }
    if (listen(listen_fd_, 2) != 0) {
      const auto error = naim::platform::LastSocketErrorMessage();
      naim::platform::CloseSocket(listen_fd_);
      throw std::runtime_error("failed to listen skills mock server: " + error);
    }
    sockaddr_in bound_addr{};
    socklen_t bound_size = sizeof(bound_addr);
    if (getsockname(
            listen_fd_,
            reinterpret_cast<sockaddr*>(&bound_addr),
            &bound_size) != 0) {
      const auto error = naim::platform::LastSocketErrorMessage();
      naim::platform::CloseSocket(listen_fd_);
      throw std::runtime_error("failed to inspect skills mock server: " + error);
    }
    port_ = ntohs(bound_addr.sin_port);
    thread_ = std::thread([this]() { Serve(); });
  }

  ~SkillsRuntimeMockServer() {
    stop_requested_.store(true);
    Wake();
    if (naim::platform::IsSocketValid(listen_fd_)) {
      naim::platform::CloseSocket(listen_fd_);
    }
    Wait();
  }

  int port() const { return port_; }

  void Wait() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  void Wake() {
    if (port_ <= 0) {
      return;
    }
    const auto wake_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (!naim::platform::IsSocketValid(wake_fd)) {
      return;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port_));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    (void)connect(wake_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    naim::platform::CloseSocket(wake_fd);
  }

  void SendJson(naim::platform::SocketHandle client_fd, const nlohmann::json& payload) {
    const std::string body = payload.dump();
    std::ostringstream response;
    response << "HTTP/1.1 200 OK\r\n";
    response << "Content-Type: application/json\r\n";
    response << "Content-Length: " << body.size() << "\r\n";
    response << "Connection: close\r\n\r\n";
    response << body;
    const std::string serialized = response.str();
    const char* data = serialized.c_str();
    std::size_t remaining = serialized.size();
    while (remaining > 0) {
      const auto written = send(client_fd, data, remaining, 0);
      if (written <= 0) {
        break;
      }
      data += written;
      remaining -= static_cast<std::size_t>(written);
    }
  }

  void HandleOne() {
    sockaddr_in client_addr{};
    socklen_t client_size = sizeof(client_addr);
    const auto client_fd =
        accept(listen_fd_, reinterpret_cast<sockaddr*>(&client_addr), &client_size);
    if (!naim::platform::IsSocketValid(client_fd)) {
      return;
    }
    if (stop_requested_.load()) {
      naim::platform::CloseSocket(client_fd);
      return;
    }

    char buffer[4096];
    const auto read_count = recv(client_fd, buffer, sizeof(buffer), 0);
    const std::string request =
        read_count > 0 ? std::string(buffer, static_cast<std::size_t>(read_count)) : "";
    if (request.rfind("GET /v1/skills ", 0) == 0) {
      ++catalog_requests_;
      SendJson(
          client_fd,
          nlohmann::json{
              {"skills",
               nlohmann::json::array(
                   {nlohmann::json{
                       {"id", "reminder-complex-action"},
                       {"name", "Reminder ComplexAction"},
                       {"description", "Use for reminders and delayed scheduled actions."},
                       {"content", "Convert reminder requests into ComplexAction plans."},
                       {"match_terms",
                        nlohmann::json::array({"напомни", "remind", "через"})},
                       {"enabled", true},
                       {"internal", false},
                   }})}});
    } else if (request.rfind("POST /v1/skills/resolve ", 0) == 0) {
      ++resolve_requests_;
      SendJson(
          client_fd,
          nlohmann::json{
              {"skills",
               nlohmann::json::array(
                   {nlohmann::json{
                       {"id", "reminder-complex-action"},
                       {"name", "Reminder ComplexAction"},
                       {"description", "Use for reminders and delayed scheduled actions."},
                       {"content", "Convert reminder requests into ComplexAction plans."},
                       {"source", "contextual"},
                   }})},
              {"skills_session_id", nullptr}});
    } else {
      SendJson(client_fd, nlohmann::json{{"skills", nlohmann::json::array()}});
    }
    naim::platform::CloseSocket(client_fd);
  }

  void Serve() {
    while (!stop_requested_.load() && resolve_requests_.load() == 0) {
      HandleOne();
    }
  }

  naim::platform::SocketHandle listen_fd_ = naim::platform::kInvalidSocket;
  int port_ = 0;
  std::atomic<bool> stop_requested_{false};
  std::atomic<int> catalog_requests_{0};
  std::atomic<int> resolve_requests_{0};
  std::thread thread_;
};

naim::DesiredState BuildDesiredState() {
  naim::DesiredState state;
  state.plane_name = "test-plane";
  state.control_root = "/naim/shared/control/test-plane";
  state.plane_mode = naim::PlaneMode::Llm;
  state.interaction = naim::InteractionSettings{};
  state.interaction->system_prompt = "You are a test assistant.";
  state.skills = naim::SkillsSettings{};
  state.skills->enabled = true;
  naim::BrowsingSettings browsing;
  browsing.enabled = true;
  naim::BrowsingPolicySettings browsing_policy;
  browsing_policy.browser_session_enabled = true;
  browsing_policy.rendered_browser_enabled = true;
  browsing.policy = browsing_policy;
  state.browsing = browsing;

  naim::InstanceSpec skills;
  skills.name = "skills-test-plane";
  skills.role = naim::InstanceRole::Skills;
  skills.plane_name = state.plane_name;
  skills.node_name = "buildhost";
  skills.environment["NAIM_SKILLS_PORT"] = "18120";
  skills.published_ports.push_back(naim::PublishedPort{"127.0.0.1", 26182, 18120});
  state.instances.push_back(skills);

  naim::InstanceSpec webgateway;
  webgateway.name = "webgateway-test-plane";
  webgateway.role = naim::InstanceRole::Browsing;
  webgateway.plane_name = state.plane_name;
  webgateway.node_name = "buildhost";
  webgateway.environment["NAIM_WEBGATEWAY_PORT"] = "18130";
  webgateway.published_ports.push_back(naim::PublishedPort{"127.0.0.1", 26183, 18130});
  state.instances.push_back(webgateway);
  return state;
}

void WriteSnapshot(const std::filesystem::path& root, const naim::DesiredState& state) {
  std::filesystem::create_directories(root);
  std::ofstream output(root / "desired-state.v2.json", std::ios::binary | std::ios::trunc);
  output << naim::SerializeDesiredStateJson(state);
}

naim::interaction_runtime::InteractionRuntimeServer BuildServer(
    const std::filesystem::path& control_root) {
  naim::interaction_runtime::InteractionRuntimeConfig config;
  config.plane_name = "test-plane";
  config.control_root = control_root.string();
  config.controller_url = "http://controller.internal:18080";
  config.upstream_base = "http://infer-test-plane:18084/v1";
  return naim::interaction_runtime::InteractionRuntimeServer(std::move(config));
}

HttpRequest RawChatRequest(const std::string& body) {
  HttpRequest request;
  request.method = "POST";
  request.path = "/v1/chat/completions";
  request.body = body;
  return request;
}

void TestRawRequestUsesLocalSnapshot() {
  TempDir temp;
  WriteSnapshot(temp.path(), BuildDesiredState());
  auto server = BuildServer(temp.path());
  const HttpRequest request = RawChatRequest(
      R"({"messages":[{"role":"user","content":"Answer OK"}],"auto_skills":false})");

  Expect(!server.ShouldProxyRawRequestThroughController(request),
         "raw request with local snapshot should not proxy through controller");
  const auto execution = server.BuildDirectRuntimeExecution(request);
  Expect(execution.local_raw_execution, "direct execution should mark local raw path");
  Expect(execution.skills_resolve_ms == 0,
         "disabled auto_skills without skill_ids should not resolve skills");
  Expect(
      execution.request_context.payload.value(
          "_naim_skill_resolution_mode", std::string{}) == "none",
      "disabled auto_skills should be marked as no resolved skills");
}

void TestRuntimePreservesPlaneThinking() {
  for (const bool thinking_enabled : {false, true}) {
    TempDir temp;
    auto state = BuildDesiredState();
    state.interaction = naim::InteractionSettings{};
    state.interaction->thinking_enabled = thinking_enabled;
    state.interaction->response_protocol = "public-v1";
    state.interaction->response_skill_id = "test-public-response";
    state.skills->factory_skill_ids = {"test-public-response"};
    state.inference.reasoning_parser = "configured-parser";
    WriteSnapshot(temp.path(), state);
    auto server = BuildServer(temp.path());
    const nlohmann::json payload = {
        {"messages", nlohmann::json::array({{{"role", "user"}, {"content", "Hello"}}})},
        {"auto_skills", false},
        {"chat_template_kwargs", {{"enable_thinking", !thinking_enabled}}},
    };
    naim::controller::InteractionRuntimeExecutionRequest wrapped;
    wrapped.desired_state = state;
    wrapped.payload = payload;
    wrapped.resolved_policy.policy.thinking_enabled = !thinking_enabled;
    for (const auto& body : {payload.dump(),
             naim::controller::InteractionRuntimeRequestCodec{}.Serialize(wrapped)}) {
      const auto execution = server.BuildRuntimeExecution(RawChatRequest(body));
      Expect(execution.resolved_policy.policy.thinking_enabled == thinking_enabled,
             "direct and wrapped runtime policies must use the plane thinking setting");
      const auto upstream = nlohmann::json::parse(
          naim::controller::BuildInteractionUpstreamBodyPayload(
              execution.resolution, execution.request_context.payload,
              execution.force_stream, execution.resolved_policy,
              execution.structured_output_json));
      Expect(upstream.at("chat_template_kwargs") ==
                 nlohmann::json{{"enable_thinking", thinking_enabled}},
             "runtime must not restore client thinking controls");
    }
  }
}

void TestRawStructuredOutputsUsesMachineContract() {
  TempDir temp;
  WriteSnapshot(temp.path(), BuildDesiredState());
  auto server = BuildServer(temp.path());
  const HttpRequest request = RawChatRequest(
      R"({"messages":[{"role":"user","content":"Return JSON"}],"structured_outputs":{"json":{"type":"object"}}})");

  const auto execution = server.BuildDirectRuntimeExecution(request);
  Expect(execution.structured_output_json,
         "direct structured_outputs request should use the machine contract path");
  Expect(execution.request_context.structured_output_json,
         "request context should preserve the structured_outputs contract");
}

void TestStructuredOutputBrowsingReviewIsMetadataOnly() {
  TempDir temp;
  auto server = BuildServer(temp.path());
  naim::controller::PlaneInteractionResolution resolution;
  resolution.desired_state = BuildDesiredState();
  naim::controller::InteractionRequestContext context;
  context.structured_output_json = true;
  context.payload = nlohmann::json{
      {"_naim_webgateway_review", nlohmann::json{{"request", "review"}}},
      {"_naim_webgateway_context",
       nlohmann::json{{"decision", "unavailable"}, {"lookup_required", true}}},
      {"_naim_webgateway_policy",
       nlohmann::json{{"must_disclose_web_unavailable", true}}},
  };
  const std::string constrained = R"({"status":"ok","summary":"valid"})";
  HttpResponse response;
  response.status_code = 200;
  response.body = nlohmann::json{
      {"choices",
       nlohmann::json::array({nlohmann::json{
           {"message", nlohmann::json{{"role", "assistant"}, {"content", constrained}}}}})},
  }.dump();

  server.ReviewPlaneOwnedBrowsingResponse(resolution, context, &response);

  const auto reviewed = nlohmann::json::parse(response.body);
  Expect(
      reviewed.at("choices").at(0).at("message").at("content").get<std::string>() ==
          constrained,
      "WebGateway review must not rewrite constrained machine content");
  Expect(reviewed.at("webgateway").at("decision").get<std::string>() == "unavailable",
         "structured response should retain WebGateway diagnostics as metadata");
  Expect(response.headers.at("x-naim-webgateway-review-mode") == "metadata-only",
         "structured response should expose metadata-only review mode");
}

void TestRawRequestAutoSkillsUsesContextualResolver() {
  TempDir temp;
  SkillsRuntimeMockServer skills_runtime;
  auto state = BuildDesiredState();
  state.instances.front().name = "127.0.0.1";
  state.instances.front().environment["NAIM_SKILLS_PORT"] =
      std::to_string(skills_runtime.port());
  state.instances.front().published_ports.clear();
  WriteSnapshot(temp.path(), state);
  auto server = BuildServer(temp.path());
  const HttpRequest request = RawChatRequest(
      R"({"messages":[{"role":"user","content":"Через 10 минут напомни мне проверить статус."}],"auto_skills":true})");

  const auto execution = server.BuildDirectRuntimeExecution(request);
  skills_runtime.Wait();
  Expect(execution.skills_resolve_ms >= 0,
         "contextual auto skills should complete resolution");
  Expect(
      execution.request_context.payload.value(
          "_naim_skill_resolution_mode", std::string{}) == "contextual",
      "direct auto_skills should use contextual resolution");
  const auto applied =
      execution.request_context.payload.at("_naim_applied_skills");
  Expect(applied.is_array() && applied.size() == 1,
         "contextual auto skills should apply the selected skill");
  Expect(
      applied.at(0).value("id", std::string{}) == "reminder-complex-action",
      "contextual auto skills should resolve reminder skill");
  const auto auto_applied =
      execution.request_context.payload.at("_naim_auto_applied_skills");
  Expect(auto_applied.is_array() && auto_applied.size() == 1,
         "contextual selection should be reported as auto-applied");
}

void TestRawRequestFallsBackWithoutSnapshot() {
  TempDir temp;
  auto server = BuildServer(temp.path());
  const HttpRequest request = RawChatRequest(
      R"({"messages":[{"role":"user","content":"Answer OK"}]})");
  Expect(server.ShouldProxyRawRequestThroughController(request),
         "raw request without local snapshot should fall back to controller");
}

void TestWrappedRequestNeverUsesRawProxy() {
  auto state = BuildDesiredState();
  naim::controller::InteractionRuntimeExecutionRequest wrapped;
  wrapped.desired_state = state;
  wrapped.status_payload = nlohmann::json{{"plane_name", state.plane_name}};
  wrapped.payload = nlohmann::json{
      {"messages",
       nlohmann::json::array(
           {nlohmann::json{{"role", "user"}, {"content", "Answer OK"}}})}};
  wrapped.resolved_policy =
      naim::controller::InteractionCompletionPolicySupport{}.ResolvePolicy(
          state,
          wrapped.payload);
  wrapped.resolved_policy.policy.thinking_token_budget = 128;
  const auto encoded =
      naim::controller::InteractionRuntimeRequestCodec{}.Serialize(wrapped);
  const auto decoded =
      naim::controller::InteractionRuntimeRequestCodec{}.Deserialize(encoded);
  Expect(decoded.resolved_policy.policy.thinking_token_budget == 128,
         "runtime request must preserve the server reasoning budget");

  TempDir temp;
  auto server = BuildServer(temp.path());
  const HttpRequest request = RawChatRequest(
      encoded);
  Expect(!server.ShouldProxyRawRequestThroughController(request),
         "wrapped runtime request should never use raw controller proxy");
}

void TestPlaneNetworkSkillsTargetUsesContainerPort() {
  TempDir temp;
  auto server = BuildServer(temp.path());
  const auto target = server.ResolvePlaneNetworkSkillsTarget(BuildDesiredState());
  Expect(target.has_value(), "skills plane-network target should resolve");
  Expect(target->host == "skills-test-plane", "skills target should use instance DNS name");
  Expect(target->port == 18120, "skills target should use container port");
  Expect(!target->route_via_hostd_proxy, "plane-network skills target should not use hostd proxy");
}

void TestPlaneNetworkWebGatewayTargetUsesPlaneDns() {
  TempDir temp;
  auto server = BuildServer(temp.path());
  const auto target = server.ResolvePlaneNetworkWebGatewayTarget(BuildDesiredState());
  Expect(target.has_value(), "webgateway plane-network target should resolve");
  Expect(target->host == "webgateway-test-plane",
         "webgateway target should use instance DNS name");
  Expect(target->port == 18130, "webgateway target should use container port");
  Expect(target->base_path == "/v1/webgateway",
         "webgateway target should use runtime API base path");
  Expect(!target->route_via_hostd_proxy,
         "plane-network webgateway target should not use hostd proxy");
}

void TestPlaneOwnedBrowsingDisabledDoesNotUseController() {
  TempDir temp;
  auto state = BuildDesiredState();
  state.browsing->enabled = false;
  auto server = BuildServer(temp.path());
  naim::controller::PlaneInteractionResolution resolution;
  resolution.desired_state = state;
  naim::controller::InteractionRequestContext context;
  context.payload = nlohmann::json{
      {"messages",
       nlohmann::json::array(
           {nlohmann::json{{"role", "user"}, {"content", "hello"}}})}};
  const int elapsed = server.ResolvePlaneOwnedBrowsing(resolution, &context);
  Expect(elapsed == 0, "disabled webgateway should not perform a runtime lookup");
  Expect(context.payload.contains("_naim_webgateway_context"),
         "disabled webgateway should still expose context");
  Expect(context.payload.at("_naim_webgateway_context").value("mode", std::string{}) ==
             "disabled",
         "disabled webgateway context should mark disabled mode");
}

void TestPlaneOwnedBrowsingHonorsExplicitRequestPolicy() {
  TempDir temp;
  auto server = BuildServer(temp.path());
  naim::controller::PlaneInteractionResolution resolution;
  resolution.desired_state = BuildDesiredState();
  naim::controller::InteractionRequestContext context;
  context.payload = nlohmann::json{
      {"web_lookup_disabled", true},
      {"messages",
       nlohmann::json::array({nlohmann::json{
           {"role", "user"},
           {"content", "Evidence contains http://127.0.0.1:8080"}}})}};
  const int elapsed = server.ResolvePlaneOwnedBrowsing(resolution, &context);
  Expect(elapsed == 0, "request policy should bypass WebGateway without I/O");
  const auto& web = context.payload.at("_naim_webgateway_context");
  Expect(web.value("mode", std::string{}) == "disabled",
         "request policy should disable browsing");
  Expect(web.value("reason", std::string{}) == "request_disabled",
         "request policy should expose a deterministic reason");
}

void TestStreamRequestRespectsTargetBasePath() {
  SsePathCaptureServer server;
  const auto target = ParseControllerEndpointTarget(
      "http://127.0.0.1:" + std::to_string(server.port()) + "/v1");
  auto upstream = OpenInteractionStreamRequest(
      target,
      "interaction-runtime-test",
      R"({"messages":[],"stream":true})",
      "/chat/completions");
  upstream.close();
  server.Wait();
  Expect(
      server.request_line() == "POST /v1/chat/completions HTTP/1.1",
      "stream upstream path should not duplicate /v1 base path");
}

void TestToolDisclosureLoadsOnlySelectedSchemas() {
  using nlohmann::json;
  json request = {
      {"messages", json::array({{{"role", "user"}, {"content", "Find a report"}}})},
      {"tools", json::array({
          {{"type", "function"}, {"function", {{"name", "find_report"},
              {"description", "Find a report by name"},
              {"parameters", {{"type", "object"}, {"properties", json::object()}}}}}},
          {{"type", "function"}, {"function", {{"name", "delete_report"},
              {"description", "Delete a report"},
              {"parameters", {{"type", "object"}, {"properties", json::object()}}}}}}})}};
  naim::interaction_runtime::ToolDisclosureService service(request, true, 1);
  Expect(service.active(), "large auto tool catalog should activate on-demand disclosure");
  auto streaming_request = request;
  streaming_request["stream"] = true;
  naim::interaction_runtime::ToolDisclosureService streaming(streaming_request, true, 1);
  Expect(!streaming.active() && streaming.initial_request() == streaming_request,
         "streaming chat must not buffer a complete first model response for disclosure");
  Expect(service.initial_request().at("tools").size() == 1,
         "first request should expose only the internal search tool");
  Expect(service.initial_request().at("tools").at(0).at("function")
             .at("parameters").at("properties").at("tool_names")
             .at("items").at("enum").size() == 2,
         "tool selection should use exact registered names");
  const json search = {
      {"choices", json::array({{{"message", {{"role", "assistant"},
          {"tool_calls", json::array({{{"id", "call-1"}, {"type", "function"},
              {"function", {{"name", "naim_tool_search"},
                            {"arguments", "{\"tool_names\":[\"find_report\"]}"}}}}})}}}}})}};
  const auto continuation = service.ContinueAfter(search);
  Expect(continuation.has_value(), "internal search should create a continuation");
  Expect(continuation->at("tools").size() == 1,
         "continuation should contain only the relevant client schema");
  Expect(continuation->at("tools").at(0).at("function").at("name") == "find_report",
         "tool selection should preserve the original schema");
  Expect(request.at("tools").size() == 2,
         "on-demand disclosure must not mutate the original client request");

  json unknown = search;
  unknown["choices"][0]["message"]["tool_calls"][0]["function"]["arguments"] =
      "{\"tool_names\":[\"unknown\"]}";
  const auto fallback = service.ContinueAfter(unknown);
  Expect(fallback.has_value() && fallback->at("tools").size() == 2,
         "unknown tool names should restore the original client schemas");

  request["tool_choice"] = {{"type", "function"}, {"function", {{"name", "find_report"}}}};
  naim::interaction_runtime::ToolDisclosureService named(request, true, 1);
  Expect(!named.active(), "named tool choice must bypass discovery without throwing");

  json large = request;
  large.erase("tool_choice");
  for (auto& tool : large["tools"]) {
    tool["function"]["parameters"]["properties"]["context"] = {
        {"type", "string"}, {"description", std::string(12000, 'x')}};
  }
  naim::interaction_runtime::ToolDisclosureService large_catalog(large, true, 12288);
  Expect(large_catalog.active() &&
             large_catalog.initial_request().dump().size() * 3 < large.dump().size(),
         "large schemas should be omitted from the first model request");
}

void TestProvidedRuntimePreservesPayloadAndAcknowledges() {
#ifndef _WIN32
  using nlohmann::json;
  TempDir temp;
  auto state = BuildDesiredState();
  state.interaction->response_protocol = "public-v1";
  state.interaction->response_skill_id = "unrequested-response-skill";
  state.skills->factory_skill_ids = {"unrequested-response-skill"};
  state.interaction->system_prompt = "UNREQUESTED_BACKEND_CONTEXT";
  WriteSnapshot(temp.path(), state);
  SsePathCaptureServer upstream;
  auto runtime = BuildServer(temp.path());
  runtime.config_.upstream_base =
      "http://127.0.0.1:" + std::to_string(upstream.port()) + "/v1";
  const json messages = json::array(
      {{{"role", "system"}, {"content", "Supplied instruction"}},
       {{"role", "user"},
        {"content",
         json::array(
             {{{"type", "text"}, {"text", "Use the image and observations."}},
              {{"type", "image_url"},
               {"image_url", {{"url", "data:image/png;base64,aW1hZ2U="}}}}})}},
       {{"role", "assistant"},
        {"content", nullptr},
        {"tool_calls",
         json::array({{{"id", "call-1"},
                       {"type", "function"},
                       {"function",
                        {{"name", "observe"},
                         {"arguments", "{ \"exact\": 1.00 }"}}}}})}},
       {{"role", "tool"},
        {"tool_call_id", "call-1"},
        {"content", "Exact result"}}});
  const json payload{{"context_mode", "provided_only"},
                     {"store", false},
                     {"auto_skills", false},
                     {"web_lookup_disabled", true},
                     {"stream", true},
                     {"messages", messages}};
  const auto request = RawChatRequest(payload.dump());
  const auto execution = runtime.BuildRuntimeExecution(request);
  Expect(execution.request_context.payload == payload &&
             execution.skills_resolve_ms == 0,
         "provided runtime must not add Skills, context references or review");
  int sockets[2];
  Expect(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0,
         "create native stream fixture");
  runtime.ExecuteStream(sockets[0], request);
  std::string response;
  char bytes[4096];
  for (;;) {
    const auto count = recv(sockets[1], bytes, sizeof(bytes), 0);
    if (count <= 0)
      break;
    response.append(bytes, static_cast<std::size_t>(count));
  }
  close(sockets[1]);
  upstream.Wait();
  const auto received = json::parse(upstream.request_body());
  Expect(received.at("messages") == messages &&
             received.dump().find("UNREQUESTED_") == std::string::npos,
         "runtime inference body must keep exact roles, image bytes, argument "
         "strings and result IDs");
  Expect(response.find("x-naim-context-mode: provided_only") !=
                 std::string::npos &&
             response.find("[DONE]") != std::string::npos &&
             upstream.request_line() == "POST /v1/chat/completions HTTP/1.1",
         "runtime must acknowledge supplied context and stream the original "
         "response");
  auto invalid = payload;
  invalid["session_id"] = "backend-history";
  naim::controller::InteractionRuntimeExecutionRequest wrapped;
  wrapped.desired_state = state;
  wrapped.payload = invalid;
  bool rejected = false;
  try {
    (void)runtime.BuildRuntimeExecution(RawChatRequest(
        naim::controller::InteractionRuntimeRequestCodec{}.Serialize(wrapped)));
  } catch (const std::invalid_argument &) {
    rejected = true;
  }
  Expect(rejected,
         "invalid wrapped context must not fall back to direct execution");
  std::cout << "ok: provided-runtime-keeps-exact-context-and-stream-ack\n";
#endif
}

void TestQuietStreamCancellation() {
#ifndef _WIN32
  int downstream[2], upstream[2];
  Expect(socketpair(AF_UNIX, SOCK_STREAM, 0, downstream) == 0,
         "create downstream fixture");
  Expect(socketpair(AF_UNIX, SOCK_STREAM, 0, upstream) == 0,
         "create quiet upstream fixture");
  std::jthread closer([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    shutdown(downstream[1], SHUT_RDWR);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const char byte = 'x';
    (void)send(upstream[1], &byte, 1, 0);
  });
  bool cancelled = false;
  const auto start = std::chrono::steady_clock::now();
  {
    ScopedInteractionClientCancellation scope(downstream[0]);
    try {
      ScopedInteractionClientCancellation::WaitForRead(upstream[0]);
    } catch (const std::runtime_error &) {
      cancelled = true;
    }
  }
  const auto elapsed = std::chrono::steady_clock::now() - start;
  closer.join();
  for (int fd : {downstream[0], downstream[1], upstream[0], upstream[1]})
    close(fd);
  Expect(cancelled && elapsed < std::chrono::seconds(1),
         "a disconnected client must cancel a quiet stream without another "
         "upstream byte");
  std::cout << "ok: interaction-quiet-stream-cancellation\n";
#endif
}

}  // namespace

int interaction_runtime_server_tests() {
  TestProvidedRuntimePreservesPayloadAndAcknowledges();
  TestQuietStreamCancellation();
  TestRawRequestUsesLocalSnapshot();
  TestRuntimePreservesPlaneThinking();
  TestRawStructuredOutputsUsesMachineContract();
  TestStructuredOutputBrowsingReviewIsMetadataOnly();
  TestRawRequestAutoSkillsUsesContextualResolver();
  TestRawRequestFallsBackWithoutSnapshot();
  TestWrappedRequestNeverUsesRawProxy();
  TestPlaneNetworkSkillsTargetUsesContainerPort();
  TestPlaneNetworkWebGatewayTargetUsesPlaneDns();
  TestPlaneOwnedBrowsingDisabledDoesNotUseController();
  TestPlaneOwnedBrowsingHonorsExplicitRequestPolicy();
  TestStreamRequestRespectsTargetBasePath();
  TestToolDisclosureLoadsOnlySelectedSchemas();
  std::cout << "ok: interaction-runtime-server-fast-path-tests\n";
  return 0;
}

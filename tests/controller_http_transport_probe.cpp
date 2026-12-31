#include "naim/api/http/controller_http_server.h"
#include "default_settings.h"
#include "naim/api/http/route_actions.h"
#include "naim/control/interaction/interaction_dispatch_registry.h"
#include "naim/control/skills/plane_skills_target_resolver.h"
#include "naim/control/voice/plane_voice_service.h"
#include "naim/core/stop_signal.h"
#include "naim/host/app/hostd_runtime_http_proxy.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/scoped_interaction_client_cancellation.h"
#include "naim/runtime/interaction/interaction_prompt_budget.h"
#include "naim/security/crypto_utils.h"

#include <iostream>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <iterator>
#include <nlohmann/json.hpp>

using naim::HttpRequest;
using naim::HttpResponse;
using naim::ParseControllerEndpointTarget;
using naim::ScopedInteractionClientCancellation;
using naim::SendControllerHttpRequest;

namespace {
int DispatchServer(int port) {
  using namespace naim::controller;
  using Json = nlohmann::json;
  struct FixtureState {
    std::atomic<unsigned> starts{0}, completed{0}, cancelled{0};
    std::mutex mutex;
    std::condition_variable changed;
    bool released = false;
    std::shared_ptr<InteractionDispatchQueue> queue;
  };
  const auto state = std::make_shared<FixtureState>();
  naim::DesiredState synthetic;
  synthetic.plane_name = "synthetic";
  synthetic.interaction = naim::InteractionSettings{};
  synthetic.interaction->dispatch =
      naim::InteractionSettings::Dispatch{"interactive_priority", 1};
  state->queue = InteractionDispatchRegistry::Instance().ForPlane(synthetic);
  // Missing dispatch now means automatic priority. Test an explicit opt-out.
  synthetic.plane_name = "off-plane";
  synthetic.interaction->dispatch->mode = "off";
  InteractionDispatchRegistry::Instance().ForPlane(synthetic);
  if (!state->queue)
    throw std::runtime_error("Configure the isolated dispatch fixture");
  ControllerHttpServer::Deps deps;
  deps.handle_request = [state](const HttpRequest &request) {
    auto &starts = state->starts;
    auto &completed = state->completed;
    auto &cancelled = state->cancelled;
    auto &mutex = state->mutex;
    auto &changed = state->changed;
    auto &released = state->released;
    const auto &queue = state->queue;
    Json result;
    static const RouteActions<bool> completion{{"chat.complete", true}};
    if (request.path == "/status") {
      result = {{"starts", starts.load()},
                {"completed", completed.load()},
                {"cancelled", cancelled.load()},
                {"pending", queue->Pending()}};
    } else if (request.path == "/release") {
      {
        std::lock_guard lock(mutex);
        released = true;
      }
      changed.notify_all();
      result = {{"released", true}};
    } else if (const RoutedRequest routed(request); completion.Find(routed) != nullptr) {
      try {
        const auto selected = InteractionDispatchRegistry::Instance().Find(routed.Argument("id"));
        const auto permit =
            selected ? selected->Acquire(
                           InteractionRequestClass::Background,
                           std::chrono::steady_clock::now() +
                               std::chrono::seconds(10),
                           [] { ScopedInteractionClientCancellation::Check(); })
                     : nullptr;
        if (request.headers.contains("x-test-hold")) {
          std::unique_lock lock(mutex);
          released = false;
          ++starts;
          if (!changed.wait_for(lock, std::chrono::seconds(10),
                                [&] { return released; }))
            throw std::runtime_error("The fixture release expired");
        } else
          ++starts;
        ScopedInteractionClientCancellation::Check();
        ++completed;
        result = {{"completed", true}};
      } catch (...) {
        ++cancelled;
        throw;
      }
    } else
      throw std::runtime_error("Unknown fixture route");
    HttpResponse response;
    response.status_code = 200;
    response.content_type = "application/json";
    response.body = result.dump();
    return response;
  };
  TelemetryLiveStore telemetry;
  ControllerHttpServer server(std::move(deps), telemetry);
  ControllerHttpServer::Config config;
  config.db_path = ":memory:";
  config.listen_host = "127.0.0.1";
  config.listen_port = port;
  // The contract tests can leave a request open.
  const naim::StopSignal stop(std::chrono::seconds(8));
  return server.Serve(config, stop.Token());
}
} // namespace

int main(int argc, char **argv) {
  if (argc != 2 && argc != 3)
    return 2;
  try {
    const auto target = ParseControllerEndpointTarget(argv[1]);
    if (argc == 3 && std::string(argv[2]) == "dispatch-server")
      return DispatchServer(target.port);
    HttpResponse response;
    if (argc == 3 && std::string(argv[2]) == "prompt-inspect") {
      const std::string body{std::istreambuf_iterator<char>(std::cin),
                             std::istreambuf_iterator<char>()};
      const auto inspected =
          naim::interaction_runtime::InteractionPromptBudget{target}.Inspect(
              body);
      std::cout << nlohmann::json{{"status", inspected.status_code},
                                  {"body",
                                   nlohmann::json::parse(inspected.body)},
                                  {"headers", inspected.headers}}
                       .dump()
                << '\n';
      return 0;
    }
    if (argc == 3 && std::string(argv[2]) == "prompt-budget") {
      std::string body{std::istreambuf_iterator<char>(std::cin),
                       std::istreambuf_iterator<char>()};
      const auto error =
          naim::interaction_runtime::InteractionPromptBudget{target}.Prepare(
              &body);
      std::cout << nlohmann::json{{"status", error ? error->status_code : 200},
          {"body", nlohmann::json::parse(error ? error->body : body)},
          {"body_text", error ? error->body : body}}.dump() << '\n';
      return 0;
    }
    if (argc == 3 && std::string(argv[2]) == "skills-timeout") {
      response =
          naim::controller::PlaneSkillsTargetResolver::SendPlaneLocalRequest(
              "", "synthetic", target, "GET", "/", "", {}, 150).AsAnswer();
    } else if (argc == 3) {
      const std::string body = R"({"text":"a","language":"de","sampleRate":24000,"pcmBase64":"AP8BgA==","phonemes":[{"phoneme":"a"}]})";
      const bool foreign = std::string(argv[2]).find("foreign") != std::string::npos;
      if (std::string(argv[2]).starts_with("hostd-alignment")) {
        naim::hostd::HostdRuntimeHttpProxy proxy("");
        const auto value = proxy.Send(target.host, target.port, "POST",
            std::string(argv[2]) != "hostd-alignment-other" ? "/v1/audio/alignment" : "/v1/audio/alignment/other", body,
            {{"Content-Type", "application/json"}, {"Authorization", "Bearer synthetic-forged"}},
            naim::hostd::HostdRuntimeProxyPolicy::VoiceMaker, {},
            foreign ? "foreign" : "synthetic");
        response.status_code = value.status_code;
        response.body = value.body;
        response.headers = value.headers;
      } else {
        naim::DesiredState state;
        state.plane_name = foreign ? "foreign" : "synthetic";
        state.voice_maker.emplace();
        state.voice_maker->enabled = true;
        naim::InstanceSpec instance;
        instance.role = naim::InstanceRole::VoiceMaker;
        instance.node_name = "controller-local";
        instance.published_ports = {naim::PublishedPort{target.host, target.port, target.port}};
        state.instances.push_back(instance);
        const auto value = naim::controller::PlaneVoiceMakerService(
                               naim::test::kDefaultSettings.control.node_names)
                               .ProxyPlaneVoiceMakerRequest(
                                   "", state, "POST", "/audio/alignment", body,
                                   {{"Content-Type", "application/json"}}, nullptr, nullptr);
        if (!value) return 1;
        response = value->AsAnswer();
      }
    } else {
      response = SendControllerHttpRequest(target, "GET", "/", "", {}, 3000);
    }
    std::cout << nlohmann::json{{"status", response.status_code}, {"body_size", response.body.size()},
        {"body_hash", naim::ComputeSha256Hex(response.body)}, {"headers", response.headers}}.dump() << '\n';
    return 0;
  } catch (const std::exception &) {
    std::cout << "{\"status\":\"invalid_response\"}\n";
    return 1;
  }
}

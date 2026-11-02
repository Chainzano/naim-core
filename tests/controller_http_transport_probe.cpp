#include "app/hostd_runtime_http_proxy.h"
#include "http/controller_http_transport.h"
#include "interaction/interaction_prompt_budget.h"
#include "naim/security/crypto_utils.h"
#include "skills/plane_skills_target_resolver.h"
#include "voice/plane_voice_service.h"

#include <iostream>
#include <iterator>
#include <nlohmann/json.hpp>

int main(int argc, char** argv) {
  if (argc != 2 && argc != 3) return 2;
  try {
    const auto target = ParseControllerEndpointTarget(argv[1]);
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
      std::string body{std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>()};
      const auto error = naim::interaction_runtime::InteractionPromptBudget{target}.Prepare(&body);
      std::cout << nlohmann::json{{"status", error ? error->status_code : 200},
          {"body", nlohmann::json::parse(error ? error->body : body)},
          {"body_text", error ? error->body : body}}.dump() << '\n';
      return 0;
    }
    if (argc == 3 && std::string(argv[2]) == "skills-timeout") {
      response =
          naim::controller::PlaneSkillsTargetResolver::SendPlaneLocalRequest(
              "", "synthetic", target, "GET", "/", "", {}, 150);
    } else if (argc == 3) {
      const std::string body = R"({"text":"a","language":"de","sampleRate":24000,"pcmBase64":"AP8BgA==","phonemes":[{"phoneme":"a"}]})";
      const bool foreign = std::string(argv[2]).find("foreign") != std::string::npos;
      if (std::string(argv[2]).starts_with("hostd-alignment")) {
        naim::hostd::HostdRuntimeHttpProxy proxy;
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
        const auto value = naim::controller::PlaneVoiceMakerService().ProxyPlaneVoiceMakerRequest(
            "", state, "POST", "/audio/alignment", body, {{"Content-Type", "application/json"}}, nullptr, nullptr);
        if (!value) return 1;
        response = *value;
      }
    } else {
      response = SendControllerHttpRequest(target, "GET", "/", "", {}, 3000);
    }
    std::cout << nlohmann::json{{"status", response.status_code}, {"body_size", response.body.size()},
        {"body_hash", naim::ComputeSha256Hex(response.body)}, {"headers", response.headers}}.dump() << '\n';
    return 0;
  } catch (const std::exception&) {
    std::cout << "{\"status\":\"invalid_response\"}\n";
    return 1;
  }
}

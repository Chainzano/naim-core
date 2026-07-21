#include <iostream>
#include <stdexcept>
#include <string>

#include "interaction/interaction_http_support.h"
#include "interaction/interaction_service.h"

#include "naim/runtime/runtime_status.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void TestInteractionSupportMatchesRuntimeOnlyPlaneObservation() {
  const naim::controller::ControllerRuntimeSupportService runtime_support_service;
  const naim::controller::DesiredStatePolicyService desired_state_policy_service;
  const naim::controller::InteractionRuntimeSupportService interaction_runtime_support_service;
  const InteractionHttpSupport support(
      runtime_support_service,
      desired_state_policy_service,
      interaction_runtime_support_service);

  naim::HostObservation observation;
  observation.node_name = "remote-app-host";
  observation.instance_runtime_json = naim::SerializeRuntimeStatusListJson({
      naim::RuntimeProcessStatus{
          "app-cypher", "app", "remote-app-host", "", "", "running", "", "", 101, 0, true},
      naim::RuntimeProcessStatus{
          "skills-cypher", "skills", "remote-app-host", "", "", "running", "", "", 102, 0,
          true},
      naim::RuntimeProcessStatus{
          "webgateway-cypher", "browsing", "remote-app-host", "", "", "running", "", "", 103,
          0, true},
  });

  Expect(
      support.ObservationMatchesPlane(observation, "cypher"),
      "interaction support should match runtime-only app/skills/webgateway observations");
  Expect(
      !support.ObservationMatchesPlane(observation, "other-plane"),
      "interaction support should reject foreign runtime-only observations");

  std::cout << "ok: interaction-support-runtime-only-plane-match" << '\n';
}

void TestInteractionUpstreamErrorPreservesTypedPolicyDenial() {
  const std::string sensitive_request = "api_key=sk-test-do-not-log";
  const nlohmann::json body = {
      {"error", "webgateway_request_blocked"},
      {"message", "WebGateway policy blocked this browsing request"},
      {"retryable", false},
      {"webgateway",
       {{"lookup_state", "blocked"},
        {"lookup_attempted", false},
        {"reason", "sensitive_egress_data"},
        {"errors", {{{"message", sensitive_request}}}}}},
      {"request_excerpt", sensitive_request}};
  const naim::controller::InteractionUpstreamHttpError error(403, body.dump());

  Expect(error.status_code() == 403,
         "typed upstream policy denial should preserve HTTP 403");
  Expect(error.code() == "webgateway_request_blocked",
         "typed upstream policy denial should preserve its error code");
  Expect(!error.retryable(),
         "typed upstream policy denial should remain non-retryable");
  Expect(error.details().at("webgateway").at("lookup_attempted") == false,
         "typed upstream policy denial should preserve egress evidence");
  Expect(std::string(error.what()).find(sensitive_request) == std::string::npos,
         "upstream transport exception must not log request or response bodies");
  Expect(error.user_message().find(sensitive_request) == std::string::npos &&
             error.details().dump().find(sensitive_request) == std::string::npos,
         "typed upstream error must expose only allow-listed safe metadata");
  std::cout << "ok: interaction-upstream-typed-policy-denial" << '\n';
}

void TestInteractionUpstreamErrorNormalizesServerFailure() {
  const naim::controller::InteractionUpstreamHttpError error(
      502, R"({"error":"runtime_failed","message":"temporary failure","retryable":true})");
  Expect(error.status_code() == 503,
         "upstream server failure should normalize to service unavailable");
  Expect(error.code() == "runtime_failed",
         "typed upstream server failure should preserve its code");
  Expect(error.retryable(),
         "typed upstream server failure should remain retryable");
  std::cout << "ok: interaction-upstream-server-failure" << '\n';
}

void TestInteractionUpstreamErrorRejectsMalformedMetadataSafely() {
  const naim::controller::InteractionUpstreamHttpError error(
      403, R"({"error":42,"message":[],"retryable":"no"})");
  Expect(error.status_code() == 403,
         "malformed upstream metadata should not discard the HTTP status");
  Expect(error.code() == "upstream_request_failed",
         "malformed upstream metadata should use the safe fallback code");
  Expect(!error.retryable(),
         "malformed 4xx metadata should remain non-retryable");
  std::cout << "ok: interaction-upstream-malformed-metadata" << '\n';
}

void TestInteractionStreamErrorPreservesSafeDetails() {
  const nlohmann::json details = {
      {"webgateway",
       {{"lookup_attempted", false}, {"reason", "sensitive_egress_data"}}}};
  const naim::controller::InteractionStreamPresenter presenter;
  const auto error_event = presenter.BuildErrorEvent(
      "request-1",
      "webgateway_request_blocked",
      "WebGateway policy blocked this browsing request",
      false,
      "sentinel-analysis",
      details);
  const auto failed_event = presenter.BuildSessionFailedEvent(
      "request-1",
      "session-1",
      "webgateway_request_blocked",
      "WebGateway policy blocked this browsing request",
      false,
      naim::controller::InteractionSessionResult{},
      std::nullopt,
      details);
  Expect(error_event.at("error").at("details") == details,
         "stream error event should preserve safe upstream details");
  Expect(failed_event.at("error").at("details") == details,
         "stream session failure should preserve safe upstream details");
  std::cout << "ok: interaction-stream-typed-error-details" << '\n';
}

}  // namespace

int interaction_http_support_tests() {
  TestInteractionSupportMatchesRuntimeOnlyPlaneObservation();
  TestInteractionUpstreamErrorPreservesTypedPolicyDenial();
  TestInteractionUpstreamErrorNormalizesServerFailure();
  TestInteractionUpstreamErrorRejectsMalformedMetadataSafely();
  TestInteractionStreamErrorPreservesSafeDetails();
  return 0;
}

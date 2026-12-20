#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/api/plane/plane_desired_state_update_handler.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/plane/plane_desired_state_request_parser.h"
#include "naim/http/controller_request_context.h"
#include "naim/http/http_message_support.h"
#include "naim/state/desired_state_v2_validator.h"

using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::HandlePlaneDesiredStateUpdate;
using naim::controller::PlaneDesiredStateRequestParser;

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void ExpectInvalid(const json& body, const std::string& name) {
  PlaneDesiredStateRequestParser parser;
  try {
    static_cast<void>(parser.ParseUpsertRequestBody(body));
  } catch (const std::exception&) {
    std::cout << "ok-invalid: " << name << '\n';
    return;
  }
  throw std::runtime_error("expected invalid parser scenario '" + name + "'");
}

json ValidPublicState() {
  return {
      {"version", 2}, {"plane_name", "test-plane"}, {"plane_mode", "llm"},
      {"model", {{"source", {{"type", "local"}, {"path", "/models/test"}}},
                  {"served_model_name", "test-model"}}},
      {"runtime", {{"engine", "vllm"}, {"distributed_backend", "mp"},
                    {"workers", 1}, {"reasoning_parser", "configured-parser"}}},
      {"interaction", {{"response_protocol", "public-v1"},
                        {"response_skill_id", "test-response"},
                        {"response_streaming_enabled", true},
                        {"action_explanations_enabled", false},
                        {"thinking_enabled", false},
                        {"reasoning_summaries_enabled", false}}},
      {"skills", {{"enabled", true}, {"factory_skill_ids", {"test-response"}}}},
  };
}

HttpRequest UpdateRequest(const std::string& body) {
  HttpRequest request;
  request.method = "PUT";
  request.path = "/api/v1/planes/test-plane";
  request.body = body;
  return request;
}

HttpResponse TestUpdateResponse(int status, const json& payload) {
  return naim::controller::HttpMessageSupport::BuildJsonResponse(
      status, payload, {{"X-Test-Common-Header", "preserved"}});
}

void ExpectBadUpdate(const std::string& body, const std::string& name) {
  int apply_calls = 0;
  const auto request = UpdateRequest(body);
  const naim::controller::ControllerRequestContext::Scope scope(request);
  const auto result = HandlePlaneDesiredStateUpdate(
      request, [&](const auto&, const auto&) {
        ++apply_calls;
        return json{{"status", "ok"}, {"exit_code", 0}};
      }, TestUpdateResponse);
  const auto error = json::parse(result.body);
  Expect(result.status_code == 400 && error.at("status") == "error" &&
             error.at("error").at("code") == "bad_request",
         name + ": invalid operator configuration must return HTTP 400");
  Expect(error.at("request").at("path") == request.path &&
             error.at("request").at("method") == "PUT" && error.at("api_version") == "v1" &&
             error.at("error").at("message").is_string(),
         name + ": validation error must retain the common response envelope");
  Expect(apply_calls == 0, name + ": rejected state must not reach apply");
  Expect(result.headers.at("X-Test-Common-Header") == "preserved",
         "validation errors must use the supplied common response builder");
  std::cout << "ok: operator-update-rejects-" << name << '\n';
}

void TestOperatorUpdateValidationBoundary() {
  const auto valid = ValidPublicState();
  naim::DesiredStateV2Validator::ValidateOrThrow(valid);
  const json result_body = {{"status", "ok"}, {"action", "upsert-plane-state"},
                            {"exit_code", 0}, {"output", "applied"}};
  for (const bool wrapped : {false, true}) {
    const json body = wrapped ? json{{"desired_state_v2", valid}} : valid;
    int apply_calls = 0;
    const auto response = HandlePlaneDesiredStateUpdate(
        UpdateRequest(body.dump()), [&](const auto& envelope, const auto& parsed) {
          ++apply_calls;
          Expect(envelope == body && parsed.desired_state_payload == valid &&
                     parsed.source_label == "api/v2",
                 "validated update must preserve the payload and version");
          return result_body;
        }, TestUpdateResponse);
    Expect(response.status_code == 200 &&
               response.body == TestUpdateResponse(200, result_body).body &&
               apply_calls == 1 && response.headers.at("X-Test-Common-Header") == "preserved",
           "valid operator update must reach apply and the common response builder");
  }
  const auto legacy = HandlePlaneDesiredStateUpdate(
      UpdateRequest(R"({"desired_state":{"plane_mode":"llm"}})"),
      [&](const auto&, const auto& parsed) {
        Expect(parsed.source_label == "api" && !parsed.desired_state_payload.contains("plane_name"),
               "legacy plane identity inference must remain in the existing apply path");
        return result_body;
      }, TestUpdateResponse);
  Expect(legacy.status_code == 200,
         "the HTTP boundary must not add a plane_name requirement to legacy desired state");
  ExpectBadUpdate("{", "malformed-json");
  ExpectBadUpdate("[]", "non-object-body");
  ExpectBadUpdate(json{{"desired_state_v2", valid}, {"desired_state", valid}}.dump(),
                  "mixed-wrappers");
  ExpectBadUpdate(json{{"desired_state_v2", json::array()}}.dump(), "non-object-state");
  auto invalid = valid;
  invalid["version"] = "2";
  ExpectBadUpdate(invalid.dump(), "wrong-version-type");
  invalid = valid;
  invalid["runtime"]["engine"] = "unsupported";
  ExpectBadUpdate(json{{"desired_state_v2", invalid}}.dump(), "runtime-engine");

  for (const auto& patch : {
           json{{"reasoning_summaries_enabled", true}},
           json{{"response_protocol", "default"}, {"action_explanations_enabled", true}},
           json{{"response_protocol", "default"}, {"thinking_enabled", true},
                {"reasoning_summaries_enabled", true}},
           json{{"response_protocol", "invalid"}},
           json{{"response_streaming_enabled", "false"}},
           json{{"reasoning_trace", "true"}},
           json{{"response_protocol", 7}}}) {
    invalid = valid;
    invalid["interaction"].update(patch);
    ExpectBadUpdate(json{{"desired_state_v2", invalid}}.dump(), "interaction-combination");
  }
  invalid = valid;
  invalid["interaction"]["thinking_enabled"] = true;
  invalid["runtime"].erase("reasoning_parser");
  ExpectBadUpdate(json{{"desired_state_v2", invalid}}.dump(), "thinking-without-parser");

  for (int failure = 0; failure < 3; ++failure) {
    int apply_calls = 0;
    const auto response = HandlePlaneDesiredStateUpdate(
        UpdateRequest(json{{"desired_state_v2", valid}}.dump()),
        [&](const auto&, const auto&) -> json {
          ++apply_calls;
          if (failure == 0)
            throw std::runtime_error("reasoning summaries require thinking_enabled");
          if (failure == 1)
            throw std::invalid_argument("unexpected apply argument failure");
          return json::object().at("missing_internal_field");
        }, TestUpdateResponse);
    Expect(response.status_code == 500 &&
               json::parse(response.body).at("error").at("code") == "internal_error" && apply_calls == 1 &&
               response.headers.at("X-Test-Common-Header") == "preserved",
           "unexpected apply failures must remain HTTP 500 regardless of type or message");
  }
  const auto refused = HandlePlaneDesiredStateUpdate(
      UpdateRequest(json{{"desired_state_v2", valid}}.dump()),
      [&](const auto&, const auto&) -> json {
        throw naim::PlaneRequestRefused("the node is not registered");
      }, TestUpdateResponse);
  const auto refused_error = json::parse(refused.body).at("error");
  Expect(refused.status_code == 400 && refused_error.at("code") == "bad_request" &&
             refused_error.at("message") == "the node is not registered",
         "a refused state must be HTTP 400 with its reason");
  const auto conflict = HandlePlaneDesiredStateUpdate(
      UpdateRequest(json{{"desired_state_v2", valid}, {"expected_generation", 4}}.dump()),
      [&](const auto&, const auto& parsed) -> json {
        Expect(parsed.expected_generation == 4, "the update must get the expected generation");
        throw naim::PlaneGenerationConflict("test-plane", 4, 6);
      }, TestUpdateResponse);
  const auto conflict_error = json::parse(conflict.body).at("error");
  Expect(conflict.status_code == 409 && conflict_error.at("code") == "generation_conflict" &&
             conflict_error.at("details").at("generation") == 6,
         "an old generation must be a conflict with the current generation");
  for (const auto& wrong : {json("4"), json(-1), json(1.5), json(nullptr), json(5000000000)}) {
    ExpectBadUpdate(json{{"desired_state_v2", valid}, {"expected_generation", wrong}}.dump(),
                    "expected-generation");
  }
  std::cout << "ok: operator-update-validation-boundary" << '\n';
}

}  // namespace

int plane_desired_state_request_parser_tests() {
    PlaneDesiredStateRequestParser parser;

    {
      const auto parsed = parser.ParseUpsertRequestBody(json{
          {"plane_name", "alpha"},
          {"plane_mode", "llm"},
      });
      Expect(parsed.source_label == "api", "raw expanded body should map to api");
      Expect(parsed.desired_state_payload.at("plane_name").get<std::string>() == "alpha",
             "raw expanded body should preserve plane_name");
      std::cout << "ok: raw-expanded-body" << '\n';
    }

    {
      const auto parsed = parser.ParseUpsertRequestBody(json{
          {"desired_state_v2",
           {
               {"version", 2},
               {"plane_name", "beta"},
               {"plane_mode", "compute"},
               {"runtime", {{"engine", "custom"}, {"workers", 1}}},
           }},
          {"artifacts_root", "var/artifacts"},
      });
      Expect(parsed.source_label == "api/v2", "desired_state_v2 wrapper should map to api/v2");
      Expect(parsed.desired_state_payload.value("version", 0) == 2,
             "desired_state_v2 wrapper should preserve version");
      std::cout << "ok: desired-state-v2-wrapper" << '\n';
    }

    {
      const auto parsed = parser.ParseUpsertRequestBody(json{
          {"version", 2},
          {"plane_name", "gamma"},
          {"plane_mode", "llm"},
          {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
          {"artifacts_root", "var/artifacts"},
          {"expected_generation", 3},
      });
      Expect(parsed.source_label == "api/v2", "raw v2 body should map to api/v2");
      Expect(!parsed.desired_state_payload.contains("artifacts_root") &&
                 !parsed.desired_state_payload.contains("expected_generation") &&
                 parsed.expected_generation == 3,
             "raw v2 body should strip the envelope fields");
      std::cout << "ok: raw-v2-body-with-envelope-field" << '\n';
    }

    ExpectInvalid(
        json{
            {"desired_state", {{"plane_name", "alpha"}}},
            {"desired_state_v2", {{"version", 2}, {"plane_name", "beta"}}},
        },
        "mixed-wrappers");

    ExpectInvalid(
        json{
            {"desired_state_v2", json::array()},
        },
        "non-object-v2-payload");

    {
      // PATCH: a merge patch changes only the named fields.
      auto current = ValidPublicState();
      current["plane_name"] = "test-plane";
      const auto body = parser.BuildPatchedUpsertBody(
          current,
          json{{"patch", {{"model", {{"served_model_name", "patched"}}},
                          {"interaction", {{"thinking_enabled", nullptr}}}}},
               {"expected_generation", 2}},
          "test-plane");
      const auto& patched = body.at("desired_state_v2");
      Expect(patched.at("model").at("served_model_name") == "patched" &&
                 patched.at("model").at("source").at("path") == "/models/test" &&
                 patched.at("runtime") == current.at("runtime"),
             "a merge patch must change only the named fields");
      Expect(!patched.at("interaction").contains("thinking_enabled"),
             "null in a merge patch must remove the field");
      Expect(parser.ParseUpsertRequestBody(body).source_label == "api/v2" &&
                 parser.ParseUpsertRequestBody(body).expected_generation == 2,
             "a patched body must parse as a v2 upsert with the expected generation");
      for (const auto& [bad, name] :
           std::vector<std::pair<json, std::string>>{
               {json::object(), "missing patch"},
               {json{{"patch", "runtime"}}, "non-object patch"},
               {json{{"patch", {{"plane_name", "other"}}}}, "renaming patch"}}) {
        bool refused = false;
        try {
          parser.BuildPatchedUpsertBody(current, bad, "test-plane");
        } catch (const std::invalid_argument&) {
          refused = true;
        }
        Expect(refused, "a " + name + " must be refused");
      }
      std::cout << "ok: desired-state-merge-patch" << '\n';
    }

    TestOperatorUpdateValidationBoundary();
    return 0;

}

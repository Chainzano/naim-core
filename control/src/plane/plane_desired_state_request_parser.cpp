#include "naim/control/plane/plane_desired_state_request_parser.h"

#include <cstdint>
#include <limits>
#include <stdexcept>

#include "naim/state/desired_state_v2_validator.h"

namespace naim::controller {

namespace {

constexpr const char* kExpectedGeneration = "expected_generation";

}  // namespace

PlaneDesiredStateRequestParser::ParsedUpsertRequest
PlaneDesiredStateRequestParser::ParseUpsertRequestBody(const nlohmann::json& body) const {
  if (!body.is_object()) {
    throw std::invalid_argument("request body must be a JSON object");
  }

  const bool has_desired_state = body.contains("desired_state");
  const bool has_desired_state_v2 = body.contains("desired_state_v2");
  if (has_desired_state && has_desired_state_v2) {
    throw std::invalid_argument(
        "request body must contain only one of desired_state or desired_state_v2");
  }

  nlohmann::json payload = has_desired_state_v2   ? body.at("desired_state_v2")
                          : has_desired_state    ? body.at("desired_state")
                                                 : StripEnvelopeFields(body);
  if (!payload.is_object()) {
    throw std::invalid_argument("desired state payload must be a JSON object");
  }

  const std::string source_label =
      has_desired_state_v2 || IsDesiredStateV2(payload) ? "api/v2" : "api";
  return ParsedUpsertRequest{
      std::move(payload),
      source_label,
      ExpectedGeneration(body),
  };
}

PlaneDesiredStateRequestParser::ParsedUpsertRequest
PlaneDesiredStateRequestParser::ParseCheckedUpsertRequestBody(const nlohmann::json& body) const {
  auto parsed = ParseUpsertRequestBody(body);
  if (parsed.source_label == "api/v2") {
    naim::DesiredStateV2Validator::ValidateOrThrow(parsed.desired_state_payload);
  }
  return parsed;
}

std::optional<int> PlaneDesiredStateRequestParser::ExpectedGeneration(
    const nlohmann::json& body) {
  if (!body.contains(kExpectedGeneration)) {
    return std::nullopt;
  }
  const auto& value = body.at(kExpectedGeneration);
  if (!value.is_number_integer() || value.get<std::int64_t>() < 0 ||
      value.get<std::int64_t>() > std::numeric_limits<int>::max()) {
    throw std::invalid_argument("expected_generation must be a whole number, 0 or more");
  }
  return value.get<int>();
}

nlohmann::json PlaneDesiredStateRequestParser::BuildPatchedUpsertBody(
    const nlohmann::json& current,
    const nlohmann::json& body,
    const std::string& plane_name) const {
  if (!body.is_object() || !body.contains("patch") || !body.at("patch").is_object()) {
    throw std::invalid_argument("body.patch must be a JSON object");
  }
  if (!current.is_object()) {
    throw std::invalid_argument("the plane has no desired_state_v2");
  }
  nlohmann::json desired = current;
  desired.merge_patch(body.at("patch"));
  if (desired.value("plane_name", std::string{}) != plane_name) {
    throw std::invalid_argument("a patch cannot change plane_name");
  }
  nlohmann::json upsert{{"desired_state_v2", std::move(desired)}};
  if (body.contains(kExpectedGeneration)) {
    upsert[kExpectedGeneration] = body.at(kExpectedGeneration);
  }
  return upsert;
}

bool PlaneDesiredStateRequestParser::IsDesiredStateV2(const nlohmann::json& value) const {
  return value.is_object() && value.value("version", 0) == 2;
}

nlohmann::json PlaneDesiredStateRequestParser::StripEnvelopeFields(
    const nlohmann::json& body) const {
  nlohmann::json payload = body;
  payload.erase("artifacts_root");
  payload.erase(kExpectedGeneration);
  return payload;
}

}  // namespace naim::controller

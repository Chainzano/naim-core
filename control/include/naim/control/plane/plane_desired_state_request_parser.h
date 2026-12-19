#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

class PlaneDesiredStateRequestParser {
 public:
  struct ParsedUpsertRequest {
    nlohmann::json desired_state_payload;
    std::string source_label;
    std::optional<int> expected_generation;
  };

  ParsedUpsertRequest ParseUpsertRequestBody(const nlohmann::json& body) const;

  // Also checks a desired_state_v2, so that a wrong state stops before a change
  // starts. Throws std::runtime_error for it.
  ParsedUpsertRequest ParseCheckedUpsertRequestBody(const nlohmann::json& body) const;

  // Applies body.patch, a JSON merge patch (RFC 7386), to the current
  // desired_state_v2 and returns an upsert body, which keeps
  // body.expected_generation. Throws std::invalid_argument
  // for a missing patch or a patch that renames the plane.
  nlohmann::json BuildPatchedUpsertBody(const nlohmann::json& current,
                                        const nlohmann::json& body,
                                        const std::string& plane_name) const;

 private:
  static std::optional<int> ExpectedGeneration(const nlohmann::json& body);
  bool IsDesiredStateV2(const nlohmann::json& value) const;
  nlohmann::json StripEnvelopeFields(const nlohmann::json& body) const;
};

}  // namespace naim::controller

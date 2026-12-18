#pragma once

#include <string>

#include <nlohmann/json.hpp>

class PlaneDesiredStateRequestParser {
 public:
  struct ParsedUpsertRequest {
    nlohmann::json desired_state_payload;
    std::string source_label;
  };

  ParsedUpsertRequest ParseUpsertRequestBody(const nlohmann::json& body) const;

  // Applies body.patch, a JSON merge patch (RFC 7386), to the current
  // desired_state_v2 and returns an upsert body. Throws std::invalid_argument
  // for a missing patch or a patch that renames the plane.
  nlohmann::json BuildPatchedUpsertBody(const nlohmann::json& current,
                                        const nlohmann::json& body,
                                        const std::string& plane_name) const;

 private:
  bool IsDesiredStateV2(const nlohmann::json& value) const;
  nlohmann::json StripEnvelopeFields(const nlohmann::json& body) const;
};

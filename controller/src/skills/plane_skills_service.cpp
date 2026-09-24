#include "skills/plane_skills_service.h"

#include <set>
#include <stdexcept>

#include "skills/plane_skill_contextual_resolver_service.h"
#include "skills/plane_skills_target_resolver.h"

namespace naim::controller {

using nlohmann::json;

bool PlaneSkillsService::IsEnabled(const DesiredState& desired_state) const {
  return desired_state.skills.has_value() && desired_state.skills->enabled;
}

std::optional<ControllerEndpointTarget> PlaneSkillsService::ResolveTarget(
    const DesiredState& desired_state) const {
  return PlaneSkillsTargetResolver::ResolvePlaneLocalTarget(desired_state);
}

bool PlaneSkillsService::ProbeTargetOk(
    const std::string& db_path,
    const DesiredState& desired_state,
    const std::string& path) const {
  const auto target = ResolveTarget(desired_state);
  if (!target.has_value()) {
    return false;
  }
  try {
    const auto response = PlaneSkillsTargetResolver::SendPlaneLocalRequest(
        db_path,
        desired_state.plane_name,
        *target,
        "GET",
        path,
        "",
        PlaneSkillsTargetResolver::DefaultJsonHeaders());
    return response.status_code == 200;
  } catch (const std::exception&) {
    return false;
  }
}

std::optional<std::string> PlaneSkillsService::ParseSessionId(const json& payload) {
  const char* field = payload.contains("skills_session_id") ? "skills_session_id" : "session_id";
  if (!payload.contains(field) || payload.at(field).is_null()) {
    return std::nullopt;
  }
  if (!payload.at(field).is_string()) {
    throw std::runtime_error(std::string(field) + " must be a string");
  }
  const std::string value = payload.at(field).get<std::string>();
  if (value.empty()) {
    throw std::runtime_error(std::string(field) + " must not be empty");
  }
  return value;
}

std::optional<std::vector<std::string>> PlaneSkillsService::ParseSkillIds(const json& payload) {
  if (!payload.contains("skill_ids") || payload.at("skill_ids").is_null()) {
    return std::nullopt;
  }
  if (!payload.at("skill_ids").is_array()) {
    throw std::runtime_error("skill_ids must be an array");
  }
  std::vector<std::string> result;
  result.reserve(payload.at("skill_ids").size());
  std::set<std::string> seen;
  for (const auto& item : payload.at("skill_ids")) {
    if (!item.is_string()) {
      throw std::runtime_error("skill_ids items must be strings");
    }
    const std::string skill_id = item.get<std::string>();
    if (skill_id.empty()) {
      throw std::runtime_error("skill_ids items must not be empty");
    }
    if (seen.insert(skill_id).second) {
      result.push_back(skill_id);
    }
  }
  return result;
}

bool PlaneSkillsService::ParseAutoSkills(const json& payload) {
  if (!payload.contains("auto_skills") || payload.at("auto_skills").is_null()) {
    return true;
  }
  if (!payload.at("auto_skills").is_boolean()) {
    throw std::runtime_error("auto_skills must be a boolean");
  }
  return payload.at("auto_skills").get<bool>();
}

bool PlaneSkillsService::ParseSkillsRequired(const json& payload) {
  if (!payload.contains("skills_required") || payload.at("skills_required").is_null()) {
    return false;
  }
  if (!payload.at("skills_required").is_boolean()) {
    throw std::runtime_error("skills_required must be a boolean");
  }
  return payload.at("skills_required").get<bool>();
}

PlaneSkillsService::ParsedInteractionSkillRequest
PlaneSkillsService::ParseInteractionSkillRequest(const json& payload) {
  ParsedInteractionSkillRequest request;
  request.session_id = ParseSessionId(payload);
  request.skill_ids = ParseSkillIds(payload);
  request.auto_skills = ParseAutoSkills(payload);
  request.skills_required = ParseSkillsRequired(payload);
  return request;
}

void PlaneSkillsService::SetNoResolvedSkills(InteractionRequestContext* context) {
  if (context == nullptr) {
    return;
  }
  context->payload[kAppliedSkillsPayloadKey] = json::array();
  context->payload[kAutoAppliedSkillsPayloadKey] = json::array();
  context->payload[kSkillResolutionModePayloadKey] = "none";
}

json PlaneSkillsService::BuildResolveRequestPayload(
    const ParsedInteractionSkillRequest& request,
    const ContextualSkillSelection& contextual_selection) {
  json request_payload = json::object();
  if (request.session_id.has_value()) {
    request_payload["session_id"] = *request.session_id;
  }
  if (request.HasExplicitSkillIds()) {
    request_payload["skill_ids"] = *request.skill_ids;
  } else if (!contextual_selection.selected_skill_ids.empty()) {
    request_payload["skill_ids"] = contextual_selection.selected_skill_ids;
  }
  return request_payload;
}

void PlaneSkillsService::ApplyResolvedSkillMetadata(
    const ParsedInteractionSkillRequest& request,
    const ContextualSkillSelection& contextual_selection,
    const nlohmann::json& resolved_skills,
    const nlohmann::json& response_payload,
    InteractionRequestContext* context) {
  if (context == nullptr) {
    return;
  }

  json applied_skills = json::array();
  for (const auto& skill : resolved_skills) {
    if (!skill.is_object()) {
      continue;
    }
    applied_skills.push_back(
        json{{"id", skill.value("id", std::string{})},
             {"name", skill.value("name", std::string{})},
             {"source", skill.value("source", std::string{})}});
  }
  if (!resolved_skills.empty()) {
    context->payload[kSystemInstructionPayloadKey] =
        BuildSystemInstruction(resolved_skills);
  }
  context->payload[kAppliedSkillsPayloadKey] = applied_skills;
  context->payload[kAutoAppliedSkillsPayloadKey] =
      contextual_selection.mode == "contextual" ? applied_skills : json::array();
  context->payload[kSkillResolutionModePayloadKey] =
      contextual_selection.mode == "contextual" ? "contextual" : "explicit";
  if (response_payload.contains("skills_session_id") &&
      !response_payload.at("skills_session_id").is_null()) {
    context->payload[kSkillsSessionIdPayloadKey] =
        response_payload.at("skills_session_id");
  } else if (request.session_id.has_value()) {
    context->payload[kSkillsSessionIdPayloadKey] = *request.session_id;
  }
}

std::string PlaneSkillsService::BuildSystemInstruction(const json& skills) {
  std::string instruction = "Skills currently applied for this request:";
  for (const auto& skill : skills) {
    const std::string name = skill.value("name", std::string{});
    const std::string description = skill.value("description", std::string{});
    const std::string content = skill.value("content", std::string{});
    if (content.empty()) {
      continue;
    }
    instruction += "\n\nSkill: " + name;
    if (!description.empty()) {
      instruction += "\nDescription: " + description;
    }
    instruction += "\n\nInstructions:\n" + content;
  }
  return instruction;
}

std::optional<InteractionValidationError> PlaneSkillsService::ResolveInteractionSkills(
    const PlaneInteractionResolution& resolution,
    InteractionRequestContext* context) const {
  if (context == nullptr) {
    throw std::invalid_argument("interaction request context is required");
  }

  ParsedInteractionSkillRequest request;
  try {
    request = ParseInteractionSkillRequest(context->payload);
  } catch (const std::exception& error) {
    return InteractionValidationError{
        "malformed_request",
        error.what(),
        false,
        json::object(),
    };
  }

  const auto& interaction = resolution.desired_state.interaction;
  const bool public_response = interaction && interaction->response_protocol == "public-v1";
  ContextualSkillSelection contextual_selection;
  if (!request.HasExplicitSelection() &&
      request.auto_skills &&
      !resolution.db_path.empty()) {
    try {
      contextual_selection = PlaneSkillContextualResolverService().Resolve(
          resolution.db_path, resolution, context->payload);
    } catch (const std::exception& error) {
      if (request.skills_required) {
        return InteractionValidationError{
            "skills_not_ready",
            error.what(),
            true,
            json::object(),
        };
      }
      SetNoResolvedSkills(context);
      return std::nullopt;
    }
  }

  if (!request.HasExplicitSelection() && contextual_selection.mode == "none" && !public_response) {
    SetNoResolvedSkills(context);
    return std::nullopt;
  }

  if (!IsEnabled(resolution.desired_state)) {
    if (!request.HasExplicitSelection()) {
      SetNoResolvedSkills(context);
      return std::nullopt;
    }
    return InteractionValidationError{
        "skills_disabled",
        "skills are not enabled for this plane",
        false,
        json::object(),
    };
  }

  json request_payload = BuildResolveRequestPayload(request, contextual_selection);
  if (public_response) {
    auto ids = request_payload.value("skill_ids", json::array());
    if (std::find(ids.begin(), ids.end(), interaction->response_skill_id) == ids.end())
      ids.push_back(interaction->response_skill_id);
    request_payload["skill_ids"] = std::move(ids);
  }

  const auto target = ResolveTarget(resolution.desired_state);
  if (!target.has_value()) {
    return InteractionValidationError{
        "skills_not_ready",
        "skills service is not ready for this plane",
        true,
        json::object(),
    };
  }

  try {
    const HttpResponse response = PlaneSkillsTargetResolver::SendPlaneLocalRequest(
        resolution.db_path,
        resolution.desired_state.plane_name,
        *target,
        "POST",
        "/v1/skills/resolve",
        request_payload.dump(),
        PlaneSkillsTargetResolver::DefaultJsonHeaders());
    if (response.status_code == 400) {
      json error_payload = response.body.empty() ? json::object() : json::parse(response.body);
      const std::string code = error_payload.value("error", std::string("invalid_skill_reference"));
      return InteractionValidationError{
          code == "invalid_skill_reference" ? code : "invalid_skill_reference",
          error_payload.value("message", std::string("invalid skill reference")),
          false,
          json::object(),
      };
    }
    if (response.status_code != 200) {
      return InteractionValidationError{
          "skills_not_ready",
          "skills service is not ready for this plane",
          true,
          json::object(),
      };
    }

    const json response_payload =
        response.body.empty() ? json::object() : json::parse(response.body);
    const json resolved_skills = response_payload.value("skills", json::array());
    if (!resolved_skills.is_array()) {
      return InteractionValidationError{
          "upstream_invalid_response",
          "skills service returned malformed resolve payload",
          true,
          json::object(),
      };
    }
    if (public_response && std::none_of(resolved_skills.begin(), resolved_skills.end(),
        [&](const json& skill) { return skill.value("id", "") == interaction->response_skill_id &&
                                      !skill.value("content", "").empty(); }))
      return InteractionValidationError{"response_skill_unresolved", "The plane response Skill was not resolved"};
    ApplyResolvedSkillMetadata(
        request, contextual_selection, resolved_skills, response_payload, context);
  } catch (const std::exception&) {
    return InteractionValidationError{
        "skills_not_ready",
        "skills service is not ready for this plane",
        true,
        json::object(),
    };
  }

  return std::nullopt;
}

nlohmann::json PlaneSkillsService::BuildContextResolutionPayload(
    const std::string& db_path,
    const PlaneInteractionResolution& resolution,
    const nlohmann::json& payload) const {
  return PlaneSkillContextualResolverService().BuildDebugPayload(
      db_path, resolution, payload);
}

std::optional<HttpResponse> PlaneSkillsService::ProxyPlaneSkillsRequest(
    const PlaneInteractionResolution& resolution,
    const std::string& method,
    const std::string& path_suffix,
    const std::string& body,
    std::string* error_code,
    std::string* error_message) const {
  if (!IsEnabled(resolution.desired_state)) {
    if (error_code != nullptr) {
      *error_code = "skills_disabled";
    }
    if (error_message != nullptr) {
      *error_message = "skills are not enabled for this plane";
    }
    return std::nullopt;
  }

  const auto target = ResolveTarget(resolution.desired_state);
  if (!target.has_value()) {
    if (error_code != nullptr) {
      *error_code = "skills_not_ready";
    }
    if (error_message != nullptr) {
      *error_message = "skills service is not ready for this plane";
    }
    return std::nullopt;
  }

  try {
    return PlaneSkillsTargetResolver::SendPlaneLocalRequest(
        resolution.db_path,
        resolution.desired_state.plane_name,
        *target,
        method,
        PlaneSkillsTargetResolver::NormalizeSkillPathSuffix(path_suffix),
        body,
        PlaneSkillsTargetResolver::DefaultJsonHeaders());
  } catch (const std::exception&) {
    if (error_code != nullptr) {
      *error_code = "skills_not_ready";
    }
    if (error_message != nullptr) {
      *error_message = "skills service is not ready for this plane";
    }
    return std::nullopt;
  }
}

}  // namespace naim::controller

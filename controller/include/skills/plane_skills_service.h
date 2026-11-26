#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "http/controller_http_transport.h"
#include "http/controller_http_types.h"
#include "interaction/interaction_service.h"
#include "skills/plane_skill_contextual_resolver_service.h"

namespace naim::controller {

class PlaneSkillsService final {
 public:
  static constexpr const char* kSystemInstructionPayloadKey =
      "_naim_skills_system_instruction";
  static constexpr const char* kAppliedSkillsPayloadKey = "_naim_applied_skills";
  static constexpr const char* kAutoAppliedSkillsPayloadKey =
      "_naim_auto_applied_skills";
  static constexpr const char* kSkillsSessionIdPayloadKey = "_naim_skills_session_id";
  static constexpr const char* kSkillResolutionModePayloadKey =
      "_naim_skill_resolution_mode";

  // The prompt text of resolved skills: "Skill: <name>\nInstructions:\n<usage>"
  // for each instructions skill. Program skills are not put into the prompt.
  static std::string BuildSystemInstruction(const nlohmann::json& skills);
  // A resolved skill of kind instructions with a usage text.
  static bool IsInjectableSkill(const nlohmann::json& skill);

  bool IsEnabled(const DesiredState& desired_state) const;

  std::optional<ControllerEndpointTarget> ResolveTarget(
      const DesiredState& desired_state) const;

  bool ProbeTargetOk(
      const std::string& db_path,
      const DesiredState& desired_state,
      const std::string& path) const;

  std::optional<InteractionValidationError> ResolveInteractionSkills(
      const PlaneInteractionResolution& resolution,
      InteractionRequestContext* context) const;

  nlohmann::json BuildContextResolutionPayload(
      const std::string& db_path,
      const PlaneInteractionResolution& resolution,
      const nlohmann::json& payload) const;

 private:
  struct ParsedInteractionSkillRequest {
    std::optional<std::string> session_id;
    std::optional<std::vector<std::string>> skill_ids;
    bool auto_skills = true;
    bool skills_required = false;

    bool HasExplicitSkillIds() const {
      return skill_ids.has_value() && !skill_ids->empty();
    }

    bool HasExplicitSelection() const {
      return HasExplicitSkillIds();
    }
  };

  static std::optional<std::string> ParseSessionId(const nlohmann::json& payload);
  static std::optional<std::vector<std::string>> ParseSkillIds(const nlohmann::json& payload);
  static bool ParseAutoSkills(const nlohmann::json& payload);
  static bool ParseSkillsRequired(const nlohmann::json& payload);
  static ParsedInteractionSkillRequest ParseInteractionSkillRequest(
      const nlohmann::json& payload);
  static void SetNoResolvedSkills(InteractionRequestContext* context);
  static nlohmann::json BuildResolveRequestPayload(
      const ParsedInteractionSkillRequest& request,
      const ContextualSkillSelection& contextual_selection);
  static void ApplyResolvedSkillMetadata(
      const ParsedInteractionSkillRequest& request,
      const ContextualSkillSelection& contextual_selection,
      const nlohmann::json& resolved_skills,
      const nlohmann::json& response_payload,
      InteractionRequestContext* context);
};

}  // namespace naim::controller

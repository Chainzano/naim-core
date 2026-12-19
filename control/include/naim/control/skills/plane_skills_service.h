#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/interaction/interaction_service.h"
#include "naim/control/settings/controller_node_names.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

class PlaneSkillsService final {
 public:
  explicit PlaneSkillsService(const ControllerNodeNames& nodes) : nodes_(nodes) {}

  static constexpr const char* kSystemInstructionPayloadKey =
      "_naim_skills_system_instruction";
  static constexpr const char* kAppliedSkillsPayloadKey = "_naim_applied_skills";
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

 private:
  struct ParsedInteractionSkillRequest {
    std::optional<std::string> session_id;
    std::optional<std::vector<std::string>> skill_ids;

    bool HasExplicitSkillIds() const {
      return skill_ids.has_value() && !skill_ids->empty();
    }

    bool HasExplicitSelection() const {
      return HasExplicitSkillIds();
    }
  };

  static std::optional<std::string> ParseSessionId(const nlohmann::json& payload);
  static std::optional<std::vector<std::string>> ParseSkillIds(const nlohmann::json& payload);
  static ParsedInteractionSkillRequest ParseInteractionSkillRequest(
      const nlohmann::json& payload);
  static void SetNoResolvedSkills(InteractionRequestContext* context);
  static nlohmann::json BuildResolveRequestPayload(
      const ParsedInteractionSkillRequest& request);
  static void ApplyResolvedSkillMetadata(
      const ParsedInteractionSkillRequest& request,
      const nlohmann::json& resolved_skills,
      const nlohmann::json& response_payload,
      InteractionRequestContext* context);

  const ControllerNodeNames& nodes_;
};

}  // namespace naim::controller

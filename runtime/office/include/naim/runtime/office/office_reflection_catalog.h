#pragma once

#include <string>
#include <vector>

#include "naim/runtime/office/office_config.h"

namespace naim::office {

// The built-in roles and tools of the office reflection. Reflection is a set
// of regular goals of the office: a knowledge curator puts the Knowledge
// Vault of the plane in order (relations and catalog hints only, never the
// content), and a skill auditor checks the skills of the plane in
// SkillsFactory and fixes the skills that a model of the plane made.
//
// The office runs the built-in tools itself through the controller reflection
// route, so the applications that run office actions do not see them. The
// validator reserves the tool prefix and the role names.
class OfficeReflectionCatalog final {
 public:
  static constexpr const char* kToolPrefix = "naim_";
  static constexpr const char* kKnowledgeRole = "knowledge-curator";
  static constexpr const char* kSkillsRole = "skill-auditor";
  // The module rooms where the agents of the reflection roles work.
  static constexpr const char* kKnowledgeRoom = "knowledge";
  static constexpr const char* kSkillsRoom = "skills";
  // The origins of the reflection goals.
  static constexpr const char* kGoalOriginPrefix = "reflection.";
  static constexpr const char* kKnowledgeOrigin = "reflection.knowledge";
  static constexpr const char* kSkillsOrigin = "reflection.skills";
  // The built-in tool of each role that reads a part of a long action result.
  static constexpr const char* kResultPartTool = "naim_result_part";

  // True for a built-in tool: the office runs it, not an application.
  static bool IsOfficeTool(const std::string& tool);
  // The tools of the given reflection parts.
  static std::vector<OfficeConfig::Tool> Tools(bool knowledge, bool skills);
  // The tool that reads a part of a long action result of the same task.
  static OfficeConfig::Tool ResultPartTool();
  // The roles of the given reflection parts.
  static std::vector<OfficeConfig::Role> Roles(bool knowledge, bool skills);
  // The module room where an agent of `role` calls the model: the room of a
  // reflection role, else the infer room.
  static std::string WorkRoom(const std::string& role);

 private:
  // The JSON schema of an object tool argument without other keys.
  static nlohmann::json Object(nlohmann::json properties,
                               nlohmann::json required = nlohmann::json::array());
};

}  // namespace naim::office

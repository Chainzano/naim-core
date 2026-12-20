#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// Some values of a plane decide which actions run without a person: the rules,
// the tools, the assessor and the program of the office, and the effects of
// skills that the model creates. Only a person changes them, so an MCP key
// cannot save a desired state that changes a value of the stored plane.
class PlaneApprovalGuard final {
 public:
  // desired_state is the new state of the plane: version 2, or the old format.
  // Throws std::invalid_argument.
  static void Check(const std::string& db_path, const nlohmann::json& desired_state);

 private:
  // The new state as version 2.
  static nlohmann::json RequestedState(const nlohmann::json& desired_state);
  static nlohmann::json StoredState(const std::string& db_path, const std::string& plane_name);
  // A plane that does not exist has no rules.
  static void CheckRules(const nlohmann::json& stored, const nlohmann::json& next);
  // A tool of the stored plane keeps its values. A new tool has the strictest
  // effect and risk, so a tool that was removed does not come back weaker.
  static void CheckTools(const nlohmann::json& stored, const nlohmann::json& next);
  // The prompt is a part of each question to the assessor, and the image is the
  // program that asks for the approvals. A new office can have each value.
  static void CheckAssessor(const nlohmann::json& stored, const nlohmann::json& next);
  static void CheckSkillEffects(const nlohmann::json& stored, const nlohmann::json& next);
  static nlohmann::json ValueAt(const nlohmann::json& state, const std::string& path,
                                const nlohmann::json& fallback);
  [[noreturn]] static void Refuse(const std::string& field);
};

}  // namespace naim::controller

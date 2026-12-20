#include "naim/control/plane/plane_approval_guard.h"

#include <set>
#include <stdexcept>

#include "naim/state/plane_request_refused.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace naim::controller {

using nlohmann::json;

void PlaneApprovalGuard::Check(const std::string& db_path, const json& desired_state) {
  const json next = RequestedState(desired_state);
  const json stored = StoredState(db_path, next.value("plane_name", std::string{}));
  CheckRules(stored, next);
  CheckTools(stored, next);
  CheckAssessor(stored, next);
  CheckSkillEffects(stored, next);
}

json PlaneApprovalGuard::RequestedState(const json& desired_state) {
  if (desired_state.value("version", 0) == 2) {
    return desired_state;
  }
  // This step reads only the desired state, so each error is an error in it.
  try {
    return json::parse(naim::SerializeDesiredStateV2Json(
        naim::DeserializeDesiredStateJson(desired_state.dump())));
  } catch (const std::exception& error) {
    throw naim::PlaneRequestRefused(error.what());
  }
}

json PlaneApprovalGuard::StoredState(const std::string& db_path, const std::string& plane_name) {
  naim::ControllerStore store(db_path);
  store.Initialize();
  // A damaged stored state is not an error of the request.
  try {
    const auto stored = store.LoadDesiredState(plane_name);
    return stored.has_value() ? json::parse(naim::SerializeDesiredStateV2Json(*stored))
                              : json::object();
  } catch (const std::exception& error) {
    throw std::runtime_error("the stored state of plane '" + plane_name +
                             "' is not readable: " + error.what());
  }
}

void PlaneApprovalGuard::CheckRules(const json& stored, const json& next) {
  for (const std::string kind : {"external", "dangerous"}) {
    const auto path = "/office/policies/" + kind + "/allow";
    if (ValueAt(next, path, json::array()) != ValueAt(stored, path, json::array())) {
      Refuse("office.policies." + kind);
    }
  }
}

void PlaneApprovalGuard::CheckTools(const json& stored, const json& next) {
  // The defaults are the same as in the office, and they are the strictest values.
  const json defaults{{"effect", "dangerous"}, {"risk", "high"}, {"description", ""}};
  const auto tools = ValueAt(stored, "/office/tools", json::object());
  const auto next_tools = ValueAt(next, "/office/tools", json::object());
  for (const auto& [name, tool] : next_tools.items()) {
    const bool known = tools.contains(name);
    for (const auto& [field, fallback] : defaults.items()) {
      if (!known && field == "description") {
        continue;
      }
      const auto path = "/" + field;
      const auto expected = known ? ValueAt(tools.at(name), path, fallback) : fallback;
      if (ValueAt(tool, path, fallback) != expected) {
        Refuse("office.tools." + name + "." + field);
      }
    }
  }
}

void PlaneApprovalGuard::CheckAssessor(const json& stored, const json& next) {
  if (!stored.contains("office")) {
    return;
  }
  for (const std::string path : {"/office/orchestrator/prompt", "/office/image"}) {
    if (ValueAt(next, path, "") != ValueAt(stored, path, "")) {
      Refuse(path == "/office/image" ? "office.image" : "office.orchestrator.prompt");
    }
  }
}

void PlaneApprovalGuard::CheckSkillEffects(const json& stored, const json& next) {
  const auto effects = [](const json& state) {
    const auto value = ValueAt(state, "/skills/programs/model_authoring/allowed_effects",
                               naim::SkillsSettings{}.model_authoring_allowed_effects);
    // The order has no meaning. The validator refuses a value that is no list.
    return value.is_array() ? std::set<json>(value.begin(), value.end()) : std::set<json>{value};
  };
  if (effects(next) != effects(stored)) {
    Refuse("skills.programs.model_authoring.allowed_effects");
  }
}

json PlaneApprovalGuard::ValueAt(const json& state, const std::string& path,
                                 const json& fallback) {
  const json::json_pointer pointer(path);
  return state.contains(pointer) ? state.at(pointer) : fallback;
}

void PlaneApprovalGuard::Refuse(const std::string& field) {
  throw std::invalid_argument(
      field +
      " decides which actions run without a person. Only a person changes it, in the Web UI or in "
      "the CLI. Keep the value that the plane has now; a new plane or tool has the default value.");
}

}  // namespace naim::controller

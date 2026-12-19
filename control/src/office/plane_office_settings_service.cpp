#include "naim/control/office/plane_office_settings_service.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "naim/control/office/office_allow_rule.h"
#include "naim/control/office/office_work_order.h"
#include "naim/control/office/plane_office_service.h"
#include "naim/control/plane/plane_state_lock.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace naim::controller {

using nlohmann::json;

PlaneOfficeSettingsService::PlaneOfficeSettingsService(const PlaneMutationService& planes,
                                                       const ControllerNodeNames& nodes)
    : PlaneOfficeSettingsService(
          planes, [&nodes](const std::string& db_path, const std::string& plane_name) {
            PlaneOfficeRequest request;
            request.method = "GET";
            request.path_suffix = "/roles";
            return PlaneOfficeService(nodes).Proxy(db_path, plane_name, request).AsAnswer();
          }) {}

PlaneOfficeSettingsService::PlaneOfficeSettingsService(const PlaneMutationService& planes,
                                                       LoadOfficeRolesFn load_office_roles)
    : planes_(planes), load_office_roles_(std::move(load_office_roles)) {}

ServiceResult PlaneOfficeSettingsService::AddAllowRule(
    const std::string& db_path, const std::string& plane_name,
    const std::string& default_artifacts_root, const json& body) const {
  json rule;
  try {
    rule = OfficeAllowRule::Read(body);
  } catch (const std::invalid_argument& error) {
    return Refusal(ServiceOutcome::InvalidRequest, "bad_request", error.what());
  }
  return Change(db_path, plane_name, default_artifacts_root, [&](json* office) {
    const json stored =
        office->value(json::json_pointer("/policies/dangerous/allow"), json::array());
    if (std::none_of(stored.begin(), stored.end(),
                     [&](const json& entry) { return OfficeAllowRule::Same(entry, rule); })) {
      (*office)["policies"]["dangerous"]["allow"].push_back(rule);
    }
  });
}

ServiceResult PlaneOfficeSettingsService::UpdateWorkOrder(
    const std::string& db_path, const std::string& plane_name,
    const std::string& default_artifacts_root, const json& body) const {
  OfficeWorkOrder order;
  try {
    order = OfficeWorkOrder::Read(body);
  } catch (const std::invalid_argument& error) {
    return Refusal(ServiceOutcome::InvalidRequest, "bad_request", error.what());
  }
  json office_roles = json::array();
  // The office can answer slowly, so this is before the change of the plane.
  if (const auto office = StoredOffice(db_path, plane_name);
      office.value("enabled", false) && order.NeedsOfficeRoles(office)) {
    const auto answer = load_office_roles_(db_path, plane_name);
    const auto payload = json::parse(answer.body, nullptr, false);
    if (answer.status_code != 200 || !payload.is_object() ||
        !payload.value("roles", json()).is_array()) {
      return Refusal(ServiceOutcome::Conflict, "office_unavailable",
                     "The order names a role that only the running office knows, and the office "
                     "did not answer.");
    }
    office_roles = payload.at("roles");
  }
  return Change(db_path, plane_name, default_artifacts_root,
                [&](json* office) { order.ApplyTo(office, office_roles); });
}

ServiceResult PlaneOfficeSettingsService::Refusal(ServiceOutcome outcome, const std::string& code,
                                                  const std::string& message) {
  return {outcome, {{"status", code}, {"message", message}}};
}

json PlaneOfficeSettingsService::StoredOffice(const std::string& db_path,
                                              const std::string& plane_name) {
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto state = store.LoadDesiredState(plane_name);
  return state.has_value() && !state->office_json.empty() ? json::parse(state->office_json)
                                                          : json::object();
}

ServiceResult PlaneOfficeSettingsService::Change(const std::string& db_path,
                                                 const std::string& plane_name,
                                                 const std::string& default_artifacts_root,
                                                 const ChangeFn& change) const {
  const PlaneStateLock lock(db_path, plane_name);
  json state;
  std::string artifacts_root = default_artifacts_root;
  {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto plane = store.LoadPlane(plane_name);
    const auto stored = store.LoadDesiredState(plane_name);
    if (!plane.has_value() || !stored.has_value()) {
      return Refusal(ServiceOutcome::NotFound, "not_found",
                     "plane '" + plane_name + "' not found");
    }
    if (plane->state == "deleting") {
      return Refusal(ServiceOutcome::Conflict, "plane_deleting", "The plane is in deletion.");
    }
    if (!plane->artifacts_root.empty()) {
      artifacts_root = plane->artifacts_root;
    }
    state = json::parse(naim::SerializeDesiredStateV2Json(*stored));
  }
  if (!state.value("office", json::object()).value("enabled", false)) {
    return Refusal(ServiceOutcome::Conflict, "office_disabled", "The plane has no office.");
  }
  const json before = state.at("office");
  try {
    change(&state.at("office"));
    naim::DesiredStateV2Validator::ValidateOrThrow(state);
  } catch (const std::exception& error) {
    return Refusal(ServiceOutcome::InvalidRequest, "bad_request", error.what());
  }
  const bool changed = state.at("office") != before;
  if (changed) {
    const auto text = state.dump();
    try {
      planes_.CheckPlaneState(db_path, text, artifacts_root, plane_name, "api/v2");
    } catch (const std::exception& error) {
      return Refusal(ServiceOutcome::Conflict, "change_refused", error.what());
    }
    const auto saved = planes_.ExecuteUpsertPlaneStateAction(db_path, text, artifacts_root,
                                                             plane_name, "api/v2");
    if (saved.exit_code != 0) {
      throw std::runtime_error("the save of the plane failed: " + saved.output);
    }
  }
  return {ServiceOutcome::Ok,
          {{"status", "ok"},
           {"changed", changed},
           {"restart_required", PlaneMutationService::RestartRequired(db_path, plane_name)}}};
}

}  // namespace naim::controller

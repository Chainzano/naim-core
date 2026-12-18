#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/runtime/runtime_status.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller::composition_support {

std::string Trim(const std::string& value);

void AppendControllerEvent(
    naim::ControllerStore& store,
    const std::string& category,
    const std::string& event_type,
    const std::string& message,
    const nlohmann::json& payload = nlohmann::json::object(),
    const std::string& plane_name = "",
    const std::string& node_name = "",
    const std::string& worker_name = "",
    const std::optional<int>& assignment_id = std::nullopt,
    const std::optional<int>& rollout_action_id = std::nullopt,
    const std::string& severity = "info");

std::vector<naim::RuntimeProcessStatus> ParseInstanceRuntimeStatuses(
    const naim::HostObservation& observation);

bool ObservationMatchesPlane(
    const naim::HostObservation& observation,
    const std::string& plane_name);

std::vector<naim::HostObservation> FilterHostObservationsForPlane(
    const std::vector<naim::HostObservation>& observations,
    const std::string& plane_name);

bool CanFinalizeDeletedPlane(naim::ControllerStore& store, const std::string& plane_name);

}  // namespace naim::controller::composition_support

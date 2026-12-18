#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller::composition_support {

std::string Trim(const std::string& value);

std::optional<std::string> FindQueryString(
    const HttpRequest& request,
    const std::string& key);

std::optional<int> FindQueryInt(
    const HttpRequest& request,
    const std::string& key);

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

HttpResponse BuildJsonResponse(
    int status_code,
    const nlohmann::json& payload,
    const std::map<std::string, std::string>& headers = {});

}  // namespace naim::controller::composition_support

#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/runtime_result.h"
#include "naim/control/settings/controller_node_names.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/models.h"

namespace naim::controller {

class PlaneBrowsingService final {
 public:
  explicit PlaneBrowsingService(const ControllerNodeNames& nodes) : nodes_(nodes) {}

  bool IsEnabled(const DesiredState& desired_state) const;

  std::optional<ControllerEndpointTarget> ResolveTarget(
      const DesiredState& desired_state) const;

  nlohmann::json BuildStatusPayload(
      const std::string& db_path,
      const DesiredState& desired_state,
      const std::optional<std::string>& plane_state) const;

  nlohmann::json BuildStatusPayload(
      const DesiredState& desired_state,
      const std::optional<std::string>& plane_state) const;

  // timeout_ms > 0 bounds the request below the WebGateway response limit.
  std::optional<RuntimeResult> ProxyPlaneBrowsingRequest(
      const std::string& db_path,
      const DesiredState& desired_state,
      const std::string& method,
      const std::string& path_suffix,
      const std::string& body,
      std::string* error_code,
      std::string* error_message,
      int timeout_ms = 0) const;

  std::optional<RuntimeResult> ProxyPlaneBrowsingRequest(
      const DesiredState& desired_state,
      const std::string& method,
      const std::string& path_suffix,
      const std::string& body,
      std::string* error_code,
      std::string* error_message) const;

 private:
  const ControllerNodeNames& nodes_;
};

}  // namespace naim::controller

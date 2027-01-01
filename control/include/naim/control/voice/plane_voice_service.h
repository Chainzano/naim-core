#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/infra/runtime_result.h"
#include "naim/control/settings/controller_node_names.h"
#include "naim/http/controller_http_transport.h"
#include "naim/state/models.h"

namespace naim::controller {

class PlaneVoiceService final {
 public:
  explicit PlaneVoiceService(const ControllerNodeNames& nodes) : nodes_(nodes) {}

  bool IsEnabled(const DesiredState& desired_state) const;

  std::optional<ControllerEndpointTarget> ResolveTarget(
      const DesiredState& desired_state) const;

  nlohmann::json BuildStatusPayload(
      const std::string& db_path,
      const DesiredState& desired_state,
      const std::optional<std::string>& plane_state) const;

  std::optional<RuntimeResult> ProxyPlaneVoiceRequest(
      const std::string& db_path,
      const DesiredState& desired_state,
      const std::string& method,
      const std::string& path_suffix,
      const std::string& body,
      const std::vector<std::pair<std::string, std::string>>& headers,
      std::string* error_code,
      std::string* error_message, bool* definitely_not_sent = nullptr) const;

 private:
  const ControllerNodeNames& nodes_;
};

class PlaneVoiceMakerService final {
 public:
  explicit PlaneVoiceMakerService(const ControllerNodeNames& nodes) : nodes_(nodes) {}

  bool IsEnabled(const DesiredState& desired_state) const;

  std::optional<ControllerEndpointTarget> ResolveTarget(
      const DesiredState& desired_state) const;

  nlohmann::json BuildStatusPayload(
      const std::string& db_path,
      const DesiredState& desired_state,
      const std::optional<std::string>& plane_state) const;

  std::optional<RuntimeResult> ProxyPlaneVoiceMakerRequest(
      const std::string& db_path,
      const DesiredState& desired_state,
      const std::string& method,
      const std::string& path_suffix,
      const std::string& body,
      const std::vector<std::pair<std::string, std::string>>& headers,
      std::string* error_code,
      std::string* error_message, bool* definitely_not_sent = nullptr) const;

 private:
  const ControllerNodeNames& nodes_;
};

}  // namespace naim::controller

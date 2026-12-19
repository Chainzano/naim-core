#pragma once

#include <map>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/host/backend/http_hostd_backend_support.h"

namespace naim::hostd {

class HostdAppControllerSupport final : public IHttpHostdBackendSupport {
 public:
  explicit HostdAppControllerSupport(std::string_view program);

  std::string Trim(const std::string& value) const override;
  nlohmann::json SendControllerJsonRequest(
      const std::string& controller_url,
      const std::string& method,
      const std::string& path,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers = {}) const override;
  naim::HostAssignment ParseAssignmentPayload(const nlohmann::json& payload) const override;
  nlohmann::json BuildHostObservationPayload(
      const naim::HostObservation& observation) const override;
  nlohmann::json BuildHostTelemetryPayload(
      const naim::HostTelemetryFrame& frame) const override;
  nlohmann::json BuildDiskRuntimeStatePayload(
      const naim::DiskRuntimeState& state) const override;
  naim::DiskRuntimeState ParseDiskRuntimeStatePayload(
      const nlohmann::json& payload) const override;

 private:
  std::string program_;
};

}  // namespace naim::hostd

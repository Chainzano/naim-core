#pragma once

#include <functional>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

using HostRegistryEventSink = std::function<void(
    naim::ControllerStore& store,
    const std::string& event_type,
    const std::string& message,
    const nlohmann::json& payload,
    const std::string& node_name,
    const std::string& severity)>;

class HostRegistryService final {
 public:
  HostRegistryService(std::string db_path, HostRegistryEventSink event_sink);

  nlohmann::json BuildPayload(const std::optional<std::string>& node_name) const;

  // Creates a node record that waits for onboarding and returns its one-time
  // onboarding key. Throws std::invalid_argument when the node exists.
  nlohmann::json ProvisionHostPayload(const std::string& node_name) const;

  int RevokeHost(
      std::ostream& out,
      const std::string& node_name,
      const std::optional<std::string>& status_message) const;

  int RotateHostKey(
      std::ostream& out,
      const std::string& node_name,
      const std::string& public_key_base64,
      const std::optional<std::string>& status_message) const;

  nlohmann::json ResetHostOnboardingPayload(
      const std::string& node_name,
      const std::optional<std::string>& status_message) const;

  nlohmann::json SetHostStorageRolePayload(
      const std::string& node_name,
      bool enabled,
      const std::optional<std::string>& status_message) const;

  // Sets the pool (power plant) of a node. An empty pool removes it, and the
  // node is then its own plant. Throws std::invalid_argument for a bad pool
  // name and std::out_of_range for an unknown node.
  nlohmann::json SetHostPoolPayload(const std::string& node_name,
                                    const std::string& pool) const;

 private:
  std::string db_path_;
  HostRegistryEventSink event_sink_;
};

}  // namespace naim::controller

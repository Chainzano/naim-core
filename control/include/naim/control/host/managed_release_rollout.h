#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "naim/control/host/release_images.h"

namespace naim {
class ControllerStore;
struct HostAssignment;
struct RegisteredHostRecord;
}  // namespace naim

namespace naim::controller {

// Queues the update of each connected node, and of each Knowledge Vault on a
// connected node, to the images of a release. The answer names each node and
// each vault that gets no update, with the reason.
class ManagedReleaseRollout final {
 public:
  explicit ManagedReleaseRollout(std::string db_path);

  static nlohmann::json LoadManifest(const std::string& path);

  // Throws std::invalid_argument for a manifest without its required fields,
  // and then queues nothing.
  // source: where the manifest came from, for the assignments.
  nlohmann::json Start(const nlohmann::json& manifest, const std::string& source,
                       const std::optional<std::string>& status_message) const;

 private:
  struct Plan;

  void PlanNodes(ControllerStore& store, Plan& plan) const;
  void PlanKnowledgeVaults(ControllerStore& store, Plan& plan) const;
  static void AddAssignment(Plan& plan, const std::string& node_name,
                            const std::string& plane_name, const std::string& type,
                            const nlohmann::json& payload, const std::string& message);
  // Why a node cannot get an assignment now. Empty: it can.
  static std::string Absence(const std::optional<RegisteredHostRecord>& host);
  static nlohmann::json ParseObject(const std::string& text);

  std::string db_path_;
};

}  // namespace naim::controller

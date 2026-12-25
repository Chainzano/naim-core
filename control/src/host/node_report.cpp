#include "naim/control/host/node_report.h"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "naim/control/host/node_peer_links.h"
#include "naim/control/host/node_role.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/core/node_program.h"

namespace naim::controller {

using nlohmann::json;

NodeReport::NodeReport(naim::ControllerStore& store) : store_(store) {}

std::optional<NodeReport::Inventory> NodeReport::Record(const naim::HostObservation& observation,
                                                        const json& report) const {
  const auto protocols = CheckedProtocols(report);
  if (report.contains("roles")) {
    NodeRole::CheckDeclared(report.at("roles"));
  }
  store_.UpsertHostObservation(observation);
  NodePeerLinks(store_).Record(observation);
  auto host = store_.LoadRegisteredHost(observation.node_name);
  if (!host.has_value()) {
    return std::nullopt;
  }
  const auto inventory = NodeInventory::Read(*host, observation);
  auto capabilities = Capabilities(*host, inventory);
  capabilities["runtime_capabilities"] = protocols;
  // The removed program naim-hostd does not send its program.
  capabilities["program"] = report.value("program", std::string(naim::NodeProgram::kHostd));
  if (report.contains("roles")) {
    capabilities["declared_roles"] = report.at("roles");
  }
  const auto roles = capabilities.value("declared_roles", json::array());
  const auto decision = NodeRole::Decide(inventory, roles);
  // A new declaration of the node sets the storage role. After that, the
  // choice of an operator stays. A node without the hardware can only lose it.
  std::optional<bool> storage_role;
  const bool storage = std::ranges::find(roles, NodeRole::kStorage) != roles.end();
  if (!roles.empty() && capabilities.value("applied_roles", json()) != roles &&
      (!storage || decision.role != NodeRole::kIneligible)) {
    storage_role = storage && NodeRole::PermitsStorage(inventory, decision.role);
    capabilities["applied_roles"] = roles;
  }
  host->derived_role = decision.role;
  host->role_reason = decision.reason;
  host->last_inventory_scan_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  host->capabilities_json = capabilities.dump();
  return Inventory{std::move(*host), storage_role};
}

json NodeReport::CheckedProtocols(const json& report) {
  const auto runtime = report.value("runtime_capabilities", json::object());
  if (!runtime.is_object()) {
    throw std::invalid_argument("runtime capabilities must be an object");
  }
  json protocols = json::object();
  for (const std::string_view name :
       {"training_executor", "reader_checkpoint_comparison", "training_credentials",
        "training_storage_browser", "training_upload", "training_budget",
        "training_lora_pair", "training_groups", "training_groups_tls",
        "training_artifact_files", "training_workspace_release",
        "training_unpublished_work_release", "training_artifact_cleanup",
        "training_input_cache", "training_workspace_inspection"}) {
    const std::string key(name);
    const auto version = runtime.value(key, json(0));
    const int maximum = name == "training_input_cache" ? 2 : 1;
    if ((!version.is_number_unsigned() && !version.is_number_integer()) || version < 0 ||
        version > maximum) {
      throw std::invalid_argument(key + " protocol must be between 0 and " +
                                  std::to_string(maximum));
    }
    protocols[key] = version;
  }
  return protocols;
}

json NodeReport::Capabilities(const naim::RegisteredHostRecord& host,
                              const NodeInventory& inventory) {
  json capabilities = json::parse(host.capabilities_json, nullptr, false);
  if (!capabilities.is_object()) {
    capabilities = json::object();
  }
  if (!inventory.storage_root.empty()) {
    capabilities["storage_root"] = inventory.storage_root;
  }
  if (inventory.total_memory_bytes > 0) {
    capabilities["total_memory_bytes"] = inventory.total_memory_bytes;
  }
  capabilities["gpu_count"] = inventory.gpu_count;
  if (inventory.has_storage_capacity) {
    capabilities["storage_total_bytes"] = inventory.storage_total_bytes;
    capabilities["storage_free_bytes"] = inventory.storage_free_bytes;
  }
  return capabilities;
}

}  // namespace naim::controller

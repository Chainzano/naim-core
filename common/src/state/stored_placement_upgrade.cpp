#include "naim/state/stored_placement_upgrade.h"

#include <iostream>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {

StoredPlacementUpgrade::StoredPlacementUpgrade(sqlite3* db) : db_(db) {}

int StoredPlacementUpgrade::Run() {
  std::vector<std::pair<std::string, std::string>> records;
  {
    SqliteStatement statement(db_, "SELECT name, desired_state_json FROM planes;");
    while (statement.StepRow()) {
      records.emplace_back(sqlite_store_support::ToColumnText(statement.raw(), 0),
                           sqlite_store_support::ToColumnText(statement.raw(), 1));
    }
  }

  sqlite_store_support::Exec(db_, "BEGIN IMMEDIATE TRANSACTION;");
  int changed = 0;
  try {
    for (const auto& [plane_name, text] : records) {
      const auto state = nlohmann::json::parse(text, nullptr, false);
      if (!state.is_object() || state.value("version", 0) != 2) {
        continue;
      }
      nlohmann::json upgraded;
      try {
        upgraded = UpgradeState(state);
      } catch (const std::runtime_error& error) {
        std::cerr << "stored placement upgrade: plane " << plane_name
                  << " stays unchanged: " << error.what() << '\n';
        continue;
      }
      if (upgraded == state) {
        continue;
      }
      SqliteStatement update(db_, "UPDATE planes SET desired_state_json = ?2 WHERE name = ?1;");
      update.BindText(1, plane_name);
      update.BindText(2, upgraded.dump());
      update.StepDone();
      ++changed;
    }
    sqlite_store_support::Exec(db_, "COMMIT;");
  } catch (...) {
    sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    throw;
  }
  return changed;
}

nlohmann::json StoredPlacementUpgrade::UpgradeState(const nlohmann::json& state) {
  if (!state.is_object() || state.value("version", 0) != 2) {
    return state;
  }
  nlohmann::json result = state;

  nlohmann::json topology_nodes = nlohmann::json::array();
  if (result.contains("topology")) {
    if (result.at("topology").is_object()) {
      topology_nodes = result.at("topology").value("nodes", nlohmann::json::array());
    }
    result.erase("topology");
  }
  nlohmann::json placement = result.value("placement", nlohmann::json::object());
  std::string primary_node;
  if (placement.contains("primary_node")) {
    primary_node = placement.value("primary_node", std::string{});
    placement.erase("primary_node");
  }

  std::string execution_node = placement.value("execution_node", std::string{});
  if (execution_node.empty()) {
    execution_node = primary_node;
  }
  if (execution_node.empty() && result.contains("infer") && result.at("infer").is_object()) {
    execution_node = result.at("infer").value("node", std::string{});
  }
  for (const auto& node : topology_nodes) {
    if (!execution_node.empty()) {
      break;
    }
    if (node.value("execution_mode", std::string{}) != "worker-only") {
      execution_node = node.value("name", std::string{});
    }
  }
  if (execution_node.empty() && !topology_nodes.empty()) {
    execution_node = topology_nodes.front().value("name", std::string{});
  }

  std::string worker_node;
  for (const char* service_name : {"infer", "worker", "app", "skills", "webgateway", "browsing"}) {
    if (!result.contains(service_name) || !result.at(service_name).is_object()) {
      continue;
    }
    auto& service = result.at(service_name);
    const std::string node = service.value("node", std::string{});
    service.erase("node");
    if (!node.empty() && node != execution_node) {
      if (std::string(service_name) != "worker") {
        throw std::runtime_error(std::string(service_name) + ".node " + node +
                                 " differs from execution node " + execution_node);
      }
      worker_node = node;
    }
    MoveVolumesToStorage(&service, service_name);
  }
  if (result.contains("apps") && result.at("apps").is_array()) {
    for (auto& app : result.at("apps")) {
      if (!app.is_object()) {
        continue;
      }
      const std::string node = app.value("node", std::string{});
      app.erase("node");
      if (!node.empty() && node != execution_node) {
        throw std::runtime_error("apps[].node " + node + " differs from execution node " +
                                 execution_node);
      }
      MoveVolumesToStorage(&app, "apps[]");
    }
  }

  const int workers =
      result.contains("runtime") && result.at("runtime").is_object()
          ? result.at("runtime").value("workers", 1)
          : 1;
  nlohmann::json* worker =
      result.contains("worker") && result.at("worker").is_object() ? &result.at("worker")
                                                                   : nullptr;
  const nlohmann::json worker_nodes =
      ResolveWorkerNodes(worker, execution_node, worker_node, workers);

  if (execution_node.empty()) {
    return result;
  }
  placement["execution_node"] = execution_node;
  if (!worker_nodes.empty()) {
    placement["worker_nodes"] = worker_nodes;
  }
  result["placement"] = std::move(placement);
  return result;
}

void StoredPlacementUpgrade::MoveVolumesToStorage(nlohmann::json* service,
                                                  const std::string& where) {
  if (!service->contains("volumes")) {
    return;
  }
  const nlohmann::json volumes = service->at("volumes");
  service->erase("volumes");
  if (!volumes.is_array() || volumes.empty()) {
    return;
  }
  const auto& volume = volumes.front();
  if (volumes.size() != 1 || volume.value("type", std::string("persistent")) != "persistent") {
    throw std::runtime_error(where + ".volumes has no storage equivalent");
  }
  if (!service->contains("storage")) {
    (*service)["storage"] = {
        {"size_gb", volume.at("size_gb")},
        {"mount_path", volume.at("mount_path")},
    };
  }
}

nlohmann::json StoredPlacementUpgrade::ResolveWorkerNodes(nlohmann::json* worker,
                                                          const std::string& execution_node,
                                                          const std::string& worker_node,
                                                          int workers) {
  nlohmann::json worker_nodes = nlohmann::json::array();
  if (!worker_node.empty()) {
    for (int index = 0; index < workers; ++index) {
      worker_nodes.push_back(worker_node);
    }
  }
  if (worker == nullptr || !worker->contains("assignments")) {
    return worker_nodes;
  }
  const nlohmann::json assignments = worker->at("assignments");
  worker->erase("assignments");
  if (!assignments.is_array() || assignments.empty()) {
    return worker_nodes;
  }

  nlohmann::json assignment_nodes = nlohmann::json::array();
  nlohmann::json gpu_devices = nlohmann::json::array();
  std::set<std::string> unique_devices;
  bool nodes_differ = false;
  for (const auto& assignment : assignments) {
    const std::string node = assignment.value("node", execution_node);
    nodes_differ = nodes_differ || node != execution_node;
    assignment_nodes.push_back(node);
    const std::string gpu_device = assignment.value("gpu_device", std::string{});
    if (!gpu_device.empty()) {
      gpu_devices.push_back(gpu_device);
      unique_devices.insert(gpu_device);
    }
  }
  if (nodes_differ) {
    worker_nodes = std::move(assignment_nodes);
  }
  if (gpu_devices.size() == assignments.size()) {
    if (unique_devices.size() == 1) {
      (*worker)["gpu_device"] = *unique_devices.begin();
    } else {
      (*worker)["gpu_devices"] = std::move(gpu_devices);
    }
  } else if (!gpu_devices.empty()) {
    throw std::runtime_error("some worker.assignments have no gpu_device");
  }
  return worker_nodes;
}

}  // namespace naim

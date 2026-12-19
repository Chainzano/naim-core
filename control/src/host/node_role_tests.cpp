#include "naim/control/host/node_role.h"

#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace {

using naim::controller::NodeInventory;
using naim::controller::NodeRole;
using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) throw std::runtime_error(message);
}

NodeInventory Node(int gpus, std::uint64_t ram_gib, std::uint64_t disk_gib) {
  NodeInventory inventory;
  inventory.storage_root = "/srv/naim";
  inventory.gpu_count = gpus;
  inventory.total_memory_bytes = ram_gib << 30;
  inventory.storage_total_bytes = disk_gib << 30;
  return inventory;
}

void ExpectRole(const NodeInventory& inventory, const json& declared, const std::string& role,
                const std::string& reason) {
  const auto decision = NodeRole::Decide(inventory, declared);
  Expect(decision.role == role && decision.reason == reason,
         declared.dump() + " gives " + decision.role + " (" + decision.reason + ")");
}

}  // namespace

int node_role_tests() {
  const auto gpu_node = Node(2, 64, 500);
  const auto cpu_node = Node(0, 64, 500);
  const std::string compute = "eligible: gpu >= 1, ram >= 32 GB, disk > 100 GB";
  ExpectRole(gpu_node, json::array(), "compute", compute);
  ExpectRole(gpu_node, {"compute"}, "compute", compute);
  ExpectRole(gpu_node, {"compute", "storage"}, "compute", compute);
  ExpectRole(gpu_node, {"storage"}, "storage", "eligible: disk > 100 GB");
  ExpectRole(cpu_node, json::array(), "storage", "eligible: no gpu, disk > 100 GB");
  ExpectRole(cpu_node, {"compute"}, "ineligible", "not eligible for compute: no gpu");
  ExpectRole(cpu_node, {"compute", "storage"}, "storage",
             "eligible: disk > 100 GB; not eligible for compute: no gpu");
  ExpectRole(Node(1, 16, 500), json::array(), "ineligible", "gpu present but ram < 32 GB");
  ExpectRole(Node(1, 64, 100), {"storage"}, "ineligible", "disk <= 100 GB");

  Expect(NodeRole::PermitsStorage(gpu_node, "compute") &&
             !NodeRole::PermitsStorage(gpu_node, "ineligible"),
         "only a node with a role can keep files");
  NodeRole::CheckDeclared({"compute", "storage"});
  for (const json& bad : {json("compute"), json{"worker"}, json{1}}) {
    bool refused = false;
    try {
      NodeRole::CheckDeclared(bad);
    } catch (const std::invalid_argument&) {
      refused = true;
    }
    Expect(refused, bad.dump() + " is accepted");
  }
  std::cout << "node_role_tests: ok\n";
  return 0;
}

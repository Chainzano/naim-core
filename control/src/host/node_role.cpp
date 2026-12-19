#include "naim/control/host/node_role.h"

#include <algorithm>
#include <cstdint>
#include <stdexcept>

namespace naim::controller {
namespace {

constexpr std::uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t kMinDiskBytes = 100 * kGiB;
constexpr std::uint64_t kMinComputeRamBytes = 32 * kGiB;

}  // namespace

NodeRole::Decision NodeRole::Decide(const NodeInventory& inventory,
                                    const nlohmann::json& declared) {
  const auto wants = [&](const char* role) {
    return declared.empty() || std::ranges::find(declared, role) != declared.end();
  };
  const bool has_gpu = inventory.gpu_count >= 1;
  const bool has_ram = inventory.total_memory_bytes >= kMinComputeRamBytes;
  if (inventory.storage_total_bytes <= kMinDiskBytes) {
    return {kIneligible, "disk <= 100 GB"};
  }
  if (wants(kCompute) && has_gpu && has_ram) {
    return {kCompute, "eligible: gpu >= 1, ram >= 32 GB, disk > 100 GB"};
  }
  const std::string no_compute = has_gpu ? "gpu present but ram < 32 GB" : "no gpu";
  if (declared.empty()) {
    return has_gpu ? Decision{kIneligible, no_compute}
                   : Decision{kStorage, "eligible: no gpu, disk > 100 GB"};
  }
  if (wants(kStorage)) {
    return {kStorage, wants(kCompute) ? "eligible: disk > 100 GB; not eligible for compute: " +
                                            no_compute
                                      : "eligible: disk > 100 GB"};
  }
  return {kIneligible, "not eligible for compute: " + no_compute};
}

void NodeRole::CheckDeclared(const nlohmann::json& declared) {
  if (!declared.is_array() || !std::ranges::all_of(declared, [](const auto& role) {
        return role == kCompute || role == kStorage;
      })) {
    throw std::invalid_argument("the roles of a node must be compute or storage");
  }
}

bool NodeRole::PermitsStorage(const NodeInventory& inventory, const std::string& role) {
  return !inventory.storage_root.empty() && inventory.storage_total_bytes > kMinDiskBytes &&
         (role == kStorage || role == kCompute);
}

}  // namespace naim::controller

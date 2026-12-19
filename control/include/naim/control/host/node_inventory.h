#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The hardware of a node, from its last report.
struct NodeInventory {
  std::string storage_root;
  int gpu_count = 0;
  std::uint64_t total_memory_bytes = 0;
  std::uint64_t storage_total_bytes = 0;
  std::uint64_t storage_free_bytes = 0;
  bool has_storage_capacity = false;

  static NodeInventory Read(const naim::RegisteredHostRecord& host,
                            const std::optional<naim::HostObservation>& observation);
};

}  // namespace naim::controller

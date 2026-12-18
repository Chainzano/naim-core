#include "naim/host/app/hostd_vulkan_memory_summary.h"

#include <algorithm>
#include <limits>

namespace naim::hostd {

HostdVulkanMemorySummary::HostdVulkanMemorySummary(const std::vector<Heap>& heaps) {
  std::uint64_t total = 0;
  std::uint64_t available = 0;
  for (const auto& heap : heaps) {
    if (!heap.device_local) continue;
    total += heap.size_bytes;
    if (heap.budget_known && heap.budget_bytes > heap.usage_bytes) {
      available += std::min(heap.budget_bytes - heap.usage_bytes, heap.size_bytes);
    }
  }
  available = std::min(available, total);
  total_mb_ = Mebibytes(total);
  free_mb_ = Mebibytes(available);
  used_mb_ = std::max(0, total_mb_ - free_mb_);
}

int HostdVulkanMemorySummary::Mebibytes(const std::uint64_t bytes) {
  return static_cast<int>(
      std::min<std::uint64_t>(bytes / (1024U * 1024U), std::numeric_limits<int>::max()));
}

}  // namespace naim::hostd

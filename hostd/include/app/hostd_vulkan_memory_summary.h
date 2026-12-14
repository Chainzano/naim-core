#pragma once

#include <cstdint>
#include <vector>

namespace naim::hostd {

// The GPU memory of one Vulkan device from its memory heaps.
// The capacity is the size of the device-local heaps: it does not change
// while a model is loaded. VK_EXT_memory_budget gives the memory that a new
// allocation can get now (budget minus the usage of this process); without
// that extension the free memory is not known and is reported as zero.
class HostdVulkanMemorySummary final {
 public:
  struct Heap {
    std::uint64_t size_bytes = 0;
    bool device_local = false;
    bool budget_known = false;
    std::uint64_t budget_bytes = 0;
    std::uint64_t usage_bytes = 0;
  };

  explicit HostdVulkanMemorySummary(const std::vector<Heap>& heaps);

  int total_mb() const { return total_mb_; }
  int used_mb() const { return used_mb_; }
  int free_mb() const { return free_mb_; }

 private:
  static int Mebibytes(std::uint64_t bytes);

  int total_mb_ = 0;
  int used_mb_ = 0;
  int free_mb_ = 0;
};

}  // namespace naim::hostd

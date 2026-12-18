#include "naim/host/app/hostd_vulkan_memory_summary.h"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

constexpr std::uint64_t kMiB = 1024U * 1024U;

}  // namespace

int hostd_vulkan_memory_summary_tests() {
  using naim::hostd::HostdVulkanMemorySummary;
  // gpu02 (Strix Halo, RADV) with a loaded model in another process:
  // host heap 36.67 GiB, device-local heap 73.33 GiB with a budget of 53.22 GiB.
  const HostdVulkanMemorySummary strix({
      {39370530816ULL, false, true, 28569792512ULL, 0},
      {78741069824ULL, true, true, 57139585024ULL, 0},
  });
  Expect(strix.total_mb() == 75093,
         "the capacity must be the size of the device-local heap, not its budget: " +
             std::to_string(strix.total_mb()));
  Expect(strix.free_mb() == 54492 && strix.used_mb() == 75093 - 54492,
         "the free memory must be the budget of the device-local heap");

  const HostdVulkanMemorySummary own_usage({{100 * kMiB, true, true, 80 * kMiB, 30 * kMiB}});
  Expect(own_usage.total_mb() == 100 && own_usage.free_mb() == 50 && own_usage.used_mb() == 50,
         "the usage of this process must not count as free memory");

  const HostdVulkanMemorySummary no_budget({{64 * kMiB, true, false, 0, 0}});
  Expect(no_budget.total_mb() == 64 && no_budget.free_mb() == 0 && no_budget.used_mb() == 64,
         "without the budget extension the free memory must be unknown (zero)");

  const HostdVulkanMemorySummary over_budget({{10 * kMiB, true, true, 20 * kMiB, 0}});
  Expect(over_budget.free_mb() == 10 && over_budget.used_mb() == 0,
         "the free memory must not be more than the heap");

  std::cout << "ok: hostd-vulkan-memory-summary\n";
  return 0;
}

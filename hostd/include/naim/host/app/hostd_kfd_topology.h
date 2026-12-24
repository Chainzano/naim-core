#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>

namespace naim::hostd {

// One GPU agent of the AMD KFD topology, as the ROCm runtime sees it.
struct KfdGpuNode {
  // Position among the KFD GPU nodes. ROCR_VISIBLE_DEVICES takes this index.
  int rocr_index = -1;
  // Local memory of the GPU agent. On an APU this is the shared GTT pool,
  // not the small firmware VRAM carve-out.
  std::uint64_t local_memory_bytes = 0;
  // Render minor reported by KFD. A GPU without a render node cannot train.
  std::optional<unsigned int> render_minor;
};

// Reads /sys/class/kfd/kfd/topology (or a test root with the same layout).
class HostdKfdTopology final {
 public:
  explicit HostdKfdTopology(
      std::filesystem::path nodes_root = "/sys/class/kfd/kfd/topology/nodes");

  // Finds the GPU node with this PCI domain and location id
  // ((bus << 8) | (device << 3) | function).
  std::optional<KfdGpuNode> FindGpu(std::uint64_t domain,
                                    std::uint64_t location_id) const;
  std::optional<KfdGpuNode> FindGpuByIndex(int rocr_index) const;
  std::optional<KfdGpuNode> FindGpuByRenderMinor(unsigned int minor) const;

 private:
  std::filesystem::path nodes_root_;
};

}  // namespace naim::hostd

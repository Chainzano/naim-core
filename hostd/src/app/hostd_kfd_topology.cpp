#include "naim/host/app/hostd_kfd_topology.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <limits>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace naim::hostd {

namespace {

constexpr std::uint64_t kHeapTypeFramebufferPublic = 1;
constexpr std::uint64_t kHeapTypeFramebufferPrivate = 2;

std::optional<std::uint64_t> ParseUnsigned(const std::string& text) {
  std::uint64_t value = 0;
  const auto* end = text.data() + text.size();
  const auto [ptr, error] = std::from_chars(text.data(), end, value);
  if (error != std::errc{} || ptr != end) {
    return std::nullopt;
  }
  return value;
}

// A KFD properties file has one "<key> <unsigned value>" pair on each line.
std::map<std::string, std::uint64_t> ReadProperties(
    const std::filesystem::path& file) {
  std::map<std::string, std::uint64_t> properties;
  std::ifstream input(file);
  std::string key;
  std::string value;
  while (input >> key >> value) {
    if (const auto parsed = ParseUnsigned(value)) {
      properties[key] = *parsed;
    }
  }
  return properties;
}

std::uint64_t PropertyOrZero(const std::map<std::string, std::uint64_t>& properties,
                             const std::string& key) {
  const auto it = properties.find(key);
  return it == properties.end() ? 0 : it->second;
}

// Sysfs entries can go away during a scan (GPU reset, hot unplug), so each
// step uses the error_code overloads, which do not throw.
std::vector<std::filesystem::path> ChildPaths(const std::filesystem::path& dir) {
  std::vector<std::filesystem::path> children;
  std::error_code error;
  for (std::filesystem::directory_iterator it(dir, error), end;
       !error && it != end;
       it.increment(error)) {
    children.push_back(it->path());
  }
  return children;
}

std::vector<std::uint64_t> SortedNodeIds(const std::filesystem::path& nodes_root) {
  std::vector<std::uint64_t> ids;
  for (const auto& child : ChildPaths(nodes_root)) {
    if (const auto id = ParseUnsigned(child.filename().string())) {
      ids.push_back(*id);
    }
  }
  std::sort(ids.begin(), ids.end());
  return ids;
}

std::uint64_t FramebufferMemoryBytes(const std::filesystem::path& node_dir) {
  std::uint64_t total = 0;
  for (const auto& bank : ChildPaths(node_dir / "mem_banks")) {
    const auto properties = ReadProperties(bank / "properties");
    const auto heap_type = PropertyOrZero(properties, "heap_type");
    if (heap_type == kHeapTypeFramebufferPublic ||
        heap_type == kHeapTypeFramebufferPrivate) {
      total += PropertyOrZero(properties, "size_in_bytes");
    }
  }
  return total;
}

KfdGpuNode DescribeGpu(int ordinal, const std::filesystem::path& node_dir,
                       const std::map<std::string, std::uint64_t>& properties) {
  KfdGpuNode node{ordinal, FramebufferMemoryBytes(node_dir), std::nullopt};
  const auto minor = PropertyOrZero(properties, "drm_render_minor");
  if (minor >= 128 && minor <= std::numeric_limits<unsigned int>::max()) {
    node.render_minor = static_cast<unsigned int>(minor);
  }
  return node;
}

}  // namespace

HostdKfdTopology::HostdKfdTopology(std::filesystem::path nodes_root)
    : nodes_root_(std::move(nodes_root)) {}

std::optional<KfdGpuNode> HostdKfdTopology::FindGpu(
    std::uint64_t domain, std::uint64_t location_id) const {
  int gpu_index = 0;
  for (const auto id : SortedNodeIds(nodes_root_)) {
    const auto node_dir = nodes_root_ / std::to_string(id);
    const auto properties = ReadProperties(node_dir / "properties");
    // CPU nodes have no SIMDs. The ROCm runtime counts only GPU nodes.
    if (PropertyOrZero(properties, "simd_count") == 0) {
      continue;
    }
    if (PropertyOrZero(properties, "domain") == domain &&
        PropertyOrZero(properties, "location_id") == location_id) {
      return DescribeGpu(gpu_index, node_dir, properties);
    }
    ++gpu_index;
  }
  return std::nullopt;
}

std::optional<KfdGpuNode> HostdKfdTopology::FindGpuByIndex(int rocr_index) const {
  int gpu_index = 0;
  for (const auto id : SortedNodeIds(nodes_root_)) {
    const auto node_dir = nodes_root_ / std::to_string(id);
    const auto properties = ReadProperties(node_dir / "properties");
    if (PropertyOrZero(properties, "simd_count") == 0) {
      continue;
    }
    if (gpu_index++ == rocr_index) {
      return DescribeGpu(rocr_index, node_dir, properties);
    }
  }
  return std::nullopt;
}

std::optional<KfdGpuNode> HostdKfdTopology::FindGpuByRenderMinor(unsigned int minor) const {
  if (minor < 128) return std::nullopt;
  int index = 0;
  for (const auto id : SortedNodeIds(nodes_root_)) {
    const auto node_dir = nodes_root_ / std::to_string(id);
    const auto properties = ReadProperties(node_dir / "properties");
    if (PropertyOrZero(properties, "simd_count") == 0) continue;
    if (PropertyOrZero(properties, "drm_render_minor") == minor)
      return DescribeGpu(index, node_dir, properties);
    ++index;
  }
  return std::nullopt;
}

}  // namespace naim::hostd

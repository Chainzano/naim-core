#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>

#include "naim/host/app/hostd_kfd_topology.h"

namespace {

namespace fs = std::filesystem;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void WriteFile(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream output(path);
  output << text;
}

void WriteNode(const fs::path& root, int id, const std::string& properties) {
  WriteFile(root / std::to_string(id) / "properties", properties);
}

void WriteBank(const fs::path& root, int id, int bank, std::uint64_t heap_type,
               std::uint64_t size) {
  WriteFile(root / std::to_string(id) / "mem_banks" / std::to_string(bank) / "properties",
            "heap_type " + std::to_string(heap_type) + "\nsize_in_bytes " +
                std::to_string(size) + "\nflags 0\n");
}

class TempRoot final {
 public:
  TempRoot()
      : path_(fs::temp_directory_path() /
              ("naim-kfd-topology-" + std::to_string(std::random_device{}()))) {
    fs::create_directories(path_);
  }
  ~TempRoot() {
    std::error_code error;
    fs::remove_all(path_, error);
  }
  TempRoot(const TempRoot&) = delete;
  TempRoot& operator=(const TempRoot&) = delete;
  const fs::path& path() const { return path_; }

 private:
  fs::path path_;
};

}  // namespace

int hostd_kfd_topology_tests() {
  {
    // Strix Halo APU (values from a Ryzen AI Max+ 395 with a 108 GB TTM limit):
    // node 0 is the CPU, node 1 is the GPU with the GTT pool as local memory.
    TempRoot root;
    WriteNode(root.path(), 0,
              "cpu_cores_count 32\nsimd_count 0\nlocation_id 0\ndomain 0\n");
    WriteBank(root.path(), 0, 0, 0, 132568383488ULL);
    WriteNode(root.path(), 1,
              "cpu_cores_count 0\nsimd_count 80\ngfx_target_version 110501\n"
              "location_id 48384\ndomain 0\ndrm_render_minor 128\nunique_id 0\n");
    WriteBank(root.path(), 1, 0, 1, 115964116992ULL);

    const naim::hostd::HostdKfdTopology topology(root.path());
    const auto gpu = topology.FindGpu(0, 48384);
    Expect(gpu.has_value(), "APU GPU node must be found by its location id");
    Expect(gpu->rocr_index == 0, "the CPU node must not count as a ROCm device");
    Expect(gpu->local_memory_bytes == 115964116992ULL,
           "APU local memory must be the KFD framebuffer bank (GTT pool)");
    const auto render = topology.FindGpuByRenderMinor(128);
    Expect(render && render->rocr_index == 0 && !topology.FindGpuByRenderMinor(129),
           "Only the reported KFD render node may be assigned");
    const auto selected = topology.FindGpuByIndex(0);
    Expect(selected && selected->render_minor == 128,
           "the assigned ROCm index must map to the KFD render node");
    Expect(!topology.FindGpuByIndex(1), "the CPU node must not shift GPU indices");
    Expect(!topology.FindGpu(0, 1).has_value(), "unknown location id must not match");
    Expect(!topology.FindGpu(0, 0).has_value(), "a CPU node must not match as a GPU");
  }
  std::cout << "ok: kfd-topology-apu-gtt-pool\n";

  {
    // Two discrete GPUs: the index follows the KFD node order, and node
    // names sort as numbers (10 after 2).
    TempRoot root;
    WriteNode(root.path(), 0, "cpu_cores_count 16\nsimd_count 0\nlocation_id 0\ndomain 0\n");
    WriteNode(root.path(), 2, "simd_count 96\nlocation_id 768\ndomain 0\n");
    WriteBank(root.path(), 2, 0, 1, 8ULL << 30);
    WriteBank(root.path(), 2, 1, 2, 16ULL << 30);
    WriteBank(root.path(), 2, 2, 0, 64ULL << 30);
    WriteNode(root.path(), 10, "simd_count 96\nlocation_id 1024\ndomain 0\ndrm_render_minor 132\n");
    WriteBank(root.path(), 10, 0, 1, 24ULL << 30);

    const naim::hostd::HostdKfdTopology topology(root.path());
    const auto first = topology.FindGpu(0, 768);
    const auto second = topology.FindGpu(0, 1024);
    Expect(first.has_value() && first->rocr_index == 0, "first GPU must have index 0");
    Expect(first->local_memory_bytes == (24ULL << 30),
           "public and private framebuffer banks must add; system banks must not");
    Expect(second.has_value() && second->rocr_index == 1, "second GPU must have index 1");
    const auto selected = topology.FindGpuByIndex(1);
    Expect(selected && selected->render_minor == 132,
           "the second GPU must map to its own render node");
    const auto no_render_node = topology.FindGpuByIndex(0);
    Expect(no_render_node && !no_render_node->render_minor,
           "missing render identity must not select a default device");
    Expect(!topology.FindGpu(1, 768).has_value(), "the PCI domain must match");
  }
  std::cout << "ok: kfd-topology-discrete-gpu-order\n";

  {
    const naim::hostd::HostdKfdTopology topology("/nonexistent/naim-kfd-topology");
    Expect(!topology.FindGpu(0, 48384).has_value(), "missing topology must give no node");
  }
  std::cout << "ok: kfd-topology-missing-root\n";
  return 0;
}

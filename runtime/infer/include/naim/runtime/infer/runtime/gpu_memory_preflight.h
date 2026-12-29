#pragma once

#include <optional>
#include <string>
#include <vector>

#include "naim/runtime/infer/runtime/infer_runtime_types.h"

namespace naim::infer {

// One GPU that the infer container sees, in the PCI order of nvidia-smi.
struct GpuMemoryDevice {
  std::string name;         // The host GPU id, for example "2".
  long long total_mib = 0;
  long long free_mib = 0;
  long long limit_mib = 0;  // The plane share of the GPU; 0 is the full GPU.
};

// Before the model engine starts, this check compares the memory that the model
// needs on each GPU of the plane with the free memory of that GPU and with the
// plane share. A shortage stops the start with the names of the GPUs and the
// missing memory.
class GpuMemoryPreflight final {
 public:
  // llama.cpp keeps this free memory on each device when it fits a model.
  static constexpr long long kMarginMiB = 1024;
  static constexpr const char* kStatusReason = "gpu-memory-insufficient";

  // The memory of each device ("CUDA0 <model> <context> <compute>") from
  // llama-fit-params --fit-print on, in device order. The Host row is skipped.
  static std::vector<long long> ParseFitPrint(const std::string& text);
  // "<total>, <free>" rows of nvidia-smi --format=csv,noheader,nounits.
  static std::vector<GpuMemoryDevice> ParseNvidiaSmi(const std::string& text);
  // The host GPU ids of a comma list in PCI order without repeats, or an empty
  // list when the value is not a list of numbers.
  static std::vector<std::string> HostDeviceIds(const std::string& visible_devices);
  // The names of the GPUs that nvidia-smi shows, in its order. The ids come from
  // NVIDIA_VISIBLE_DEVICES or, when Docker gives the GPUs as device requests
  // (the variable is "void"), from the GPUs of the plane workers on this node.
  // When no list has one id for each GPU, the names are "index <n>".
  static std::vector<std::string> DeviceNames(const std::string& visible_devices,
                                              const std::string& worker_gpu_devices,
                                              std::size_t device_count);
  // The shortage text, or nothing when the model fits on all GPUs.
  static std::optional<std::string> FindShortage(
      const std::string& node_name,
      const std::vector<GpuMemoryDevice>& devices,
      const std::vector<long long>& need_mib);
  // The llama-server arguments that change the memory of the model. TurboQuant
  // cache types become q4_0, which the default llama.cpp knows.
  static std::vector<std::string> FitArguments(const std::vector<std::string>& server_args);

  // The checks of the engines return the shortage text. A MoE cache launch on
  // NVIDIA requires an estimate from a helper that ran the MoE cache fitter.
  static std::optional<std::string> CheckLlamaServer(
      const RuntimeConfig& config,
      const std::vector<std::string>& server_args);
  static std::optional<std::string> CheckVllm(const RuntimeConfig& config);
};

}  // namespace naim::infer

#include "naim/runtime/infer/runtime/gpu_memory_preflight.h"

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using naim::infer::GpuMemoryDevice;
using naim::infer::GpuMemoryPreflight;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("gpu memory preflight: " + message);
  }
}

GpuMemoryDevice Device(const std::string& name, long long free_mib, long long limit_mib = 0) {
  GpuMemoryDevice device;
  device.name = name;
  device.total_mib = 97887;
  device.free_mib = free_mib;
  device.limit_mib = limit_mib;
  return device;
}

}  // namespace

int gpu_memory_preflight_tests() {
  // Output of llama-fit-params for one model on two GPUs.
  const auto need = GpuMemoryPreflight::ParseFitPrint(
      "CUDA0 8841 703 273 \nCUDA1 10891 1022 719 \nHost 11259 0 112 \n");
  Expect(need == std::vector<long long>({9817, 12632}), "fit rows");
  Expect(GpuMemoryPreflight::ParseFitPrint("error: invalid argument\n").empty(), "fit error");
  std::cout << "ok: fit-print rows\n";

  const auto devices = GpuMemoryPreflight::ParseNvidiaSmi("97887, 74882\n97887, 20382\n");
  Expect(devices.size() == 2 && devices[1].free_mib == 20382, "nvidia-smi rows");
  std::cout << "ok: nvidia-smi rows\n";

  Expect(GpuMemoryPreflight::HostDeviceIds("3,1") == std::vector<std::string>({"1", "3"}),
         "host ids in PCI order");
  Expect(GpuMemoryPreflight::HostDeviceIds("GPU-e12e3237").empty(), "uuid ids");
  std::cout << "ok: host GPU ids\n";

  // Docker device requests: NVIDIA_VISIBLE_DEVICES is "void" in the process.
  Expect(GpuMemoryPreflight::DeviceNames("void", "3,2,", 2) ==
             std::vector<std::string>({"2", "3"}),
         "names from the workers");
  Expect(GpuMemoryPreflight::DeviceNames("void", "0,0,", 1) == std::vector<std::string>({"0"}),
         "two workers on one GPU");
  Expect(GpuMemoryPreflight::DeviceNames("1", "0,", 1) == std::vector<std::string>({"1"}),
         "visible devices first");
  Expect(GpuMemoryPreflight::DeviceNames("void", "", 2) ==
             std::vector<std::string>({"index 0", "index 1"}),
         "index names");
  std::cout << "ok: GPU names with device requests\n";

  Expect(!GpuMemoryPreflight::FindShortage("buildhost", {Device("0", 74882, 44000)}, {22135})
              .has_value(),
         "the SampleApp model fits");
  const auto shortage = GpuMemoryPreflight::FindShortage(
      "buildhost", {Device("1", 20382), Device("2", 97252, 20000), Device("3", 59638)},
      {22135, 22135, 0});
  Expect(shortage ==
             "not enough GPU memory for the model on node buildhost: "
             "GPU 1 needs 22135 MiB, 20382 MiB free, short 1753 MiB; "
             "GPU 2 needs 22135 MiB, the plane share is 20000 MiB, short 2135 MiB",
         "shortage text: " + shortage.value_or("(none)"));
  std::cout << "ok: shortage names the GPUs and the missing memory\n";

  const auto fit_args = GpuMemoryPreflight::FitArguments(
      {"/runtime/bin/llama-server", "--host", "127.0.0.1", "--model", "/m.gguf", "--ctx-size",
       "32768", "--gpu-layers", "99", "--parallel", "1", "--cont-batching", "--jinja",
       "--override-tensor", "per_layer_token_embd=CPU", "--spec-type", "draft-mtp",
       "--no-kv-offload", "--cache-type-k", "turbo4", "-ctv", "q8_0", "--moe-cache-fit",
       "--load-mode", "none"});
  Expect(fit_args == std::vector<std::string>({"--model", "/m.gguf", "--ctx-size", "32768",
                                               "--gpu-layers", "99", "--parallel", "1",
                                               "--override-tensor", "per_layer_token_embd=CPU",
                                               "--no-kv-offload", "--cache-type-k", "q4_0",
                                               "-ctv", "q8_0", "--moe-cache-fit", "--load-mode",
                                               "none"}),
         "fit arguments");
  std::cout << "ok: fit arguments\n";
  return 0;
}

#include "naim/runtime/infer/runtime/gpu_memory_preflight.h"

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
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

class ScopedEnvironmentVariable final {
 public:
  ScopedEnvironmentVariable(const char* name, const std::string& value) : name_(name) {
    if (const char* old_value = std::getenv(name_)) {
      old_value_ = old_value;
    }
    Expect(setenv(name_, value.c_str(), 1) == 0, std::string("set ") + name_);
  }

  ~ScopedEnvironmentVariable() {
    if (old_value_) {
      setenv(name_, old_value_->c_str(), 1);
    } else {
      unsetenv(name_);
    }
  }

  ScopedEnvironmentVariable(const ScopedEnvironmentVariable&) = delete;
  ScopedEnvironmentVariable& operator=(const ScopedEnvironmentVariable&) = delete;

 private:
  const char* name_;
  std::optional<std::string> old_value_;
};

void WriteMockExecutable(const std::filesystem::path& path, std::string_view contents) {
  std::ofstream file(path);
  file << "#!/bin/sh\n" << contents;
  file.close();
  Expect(static_cast<bool>(file), "write " + path.string());
  std::filesystem::permissions(path, std::filesystem::perms::owner_exec,
                               std::filesystem::perm_options::add);
}

void CheckMoePreflight() {
  namespace fs = std::filesystem;
  struct MockDirectory {
    MockDirectory() : path((fs::temp_directory_path() / "naim-preflight-XXXXXX").string()) {
      Expect(mkdtemp(path.data()) != nullptr, "create mock executable directory");
    }
    ~MockDirectory() {
      std::error_code error;
      fs::remove_all(path, error);
    }
    std::string path;
  } directory;

  const fs::path smi = fs::path(directory.path) / "nvidia-smi";
  const fs::path fit = fs::path(directory.path) / "llama-fit-params";
  const ScopedEnvironmentVariable mock_path("PATH", directory.path);
  const ScopedEnvironmentVariable mock_fit("NAIM_LLAMA_FIT_PARAMS_BIN", fit.string());
  const ScopedEnvironmentVariable mock_gpu("NVIDIA_VISIBLE_DEVICES", "0");
  WriteMockExecutable(smi, "printf '24000, 20000\\n'\n");
  WriteMockExecutable(fit, R"sh(
    [ "$*" = '--naim-moe-cache-preflight --model /m.gguf --fit off --moe-cache-fit' ] || exit 1
    printf 'CUDA0 2000 100 100\nHost 100 0 0\nNAIM_MOE_CACHE_FIT\n'
  )sh");

  const std::vector<std::string> args{
      "llama-server", "--model", "/m.gguf", "--fit", "off", "--moe-cache-fit"};
  naim::infer::RuntimeConfig config;
  config.serving_workers.push_back({{"gpu_device", "0"}, {"memory_cap_mb", 6000}});
  Expect(!GpuMemoryPreflight::CheckLlamaServer(config, args),
         "accept the fitted MoE estimate within the plane share");

  config.serving_workers[0]["memory_cap_mb"] = 3000;
  const auto plane_shortage = GpuMemoryPreflight::CheckLlamaServer(config, args);
  Expect(plane_shortage && plane_shortage->contains("the plane share is 3000 MiB"),
         "enforce plane share after fitting");

  config.serving_workers.clear();
  WriteMockExecutable(smi, "printf '24000, 3000\\n'\n");
  const auto physical_shortage = GpuMemoryPreflight::CheckLlamaServer(config, args);
  Expect(physical_shortage && physical_shortage->contains("3000 MiB free"),
         "enforce free GPU memory after fitting");

  WriteMockExecutable(smi, "printf '24000, 20000\\n'\n");
  WriteMockExecutable(fit, "printf 'CUDA0 2000 100 100\\nHost 100 0 0\\n'\n");
  bool rejected_stale_helper = false;
  try {
    static_cast<void>(GpuMemoryPreflight::CheckLlamaServer(config, args));
  } catch (const std::runtime_error& error) {
    rejected_stale_helper = std::string_view(error.what()).contains("gave no MoE cache estimate");
  }
  Expect(rejected_stale_helper, "reject an estimate without the MoE fit marker");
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
       "--load-mode", "none", "--fit", "off", "--lazy-mode", "on", "--moe-cache-mib", "512",
       "--moe-cache-cpu-share", "0.5", "--fit-target", "2048,1024", "--threads", "4"});
  Expect(fit_args == std::vector<std::string>({"--model", "/m.gguf", "--ctx-size", "32768",
                                               "--gpu-layers", "99", "--parallel", "1",
                                               "--override-tensor", "per_layer_token_embd=CPU",
                                               "--spec-type", "draft-mtp", "--no-kv-offload",
                                               "--cache-type-k", "q4_0",
                                               "-ctv", "q8_0", "--moe-cache-fit", "--load-mode",
                                               "none", "--fit", "off", "--lazy-mode", "on",
                                               "--moe-cache-mib", "512", "--moe-cache-cpu-share",
                                               "0.5", "--fit-target", "2048,1024", "--threads",
                                               "4"}),
         "fit arguments");
  std::cout << "ok: fit arguments\n";

  CheckMoePreflight();
  std::cout << "ok: MoE preflight fit, GPU limits, and stale helper\n";
  return 0;
}

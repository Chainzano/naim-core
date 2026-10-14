#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "app/hostd_command_support.h"
#include "app/hostd_training_runtime_command_support.h"

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

fs::path MakeTempRoot() {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  auto path = fs::temp_directory_path() /
              ("naim-hostd-training-runtime-command-tests-" + std::to_string(now));
  std::error_code error;
  fs::remove_all(path, error);
  fs::create_directories(path);
  return path;
}

bool Contains(const std::string& value, const std::string& fragment) {
  return value.find(fragment) != std::string::npos;
}

}  // namespace

int hostd_training_runtime_command_support_tests() {
  const fs::path root = MakeTempRoot();
  const fs::path model_dir = root / "models" / "tiny";
  const fs::path dataset_dir = root / "datasets";
  const fs::path dataset_path = dataset_dir / "train.jsonl";
  const fs::path output_root = root / "outputs" / "train-a";
  fs::create_directories(model_dir);
  fs::create_directories(dataset_dir);
  fs::create_directories(output_root);
  {
    std::ofstream out(dataset_path);
    out << "{\"text\":\"hello\"}\n";
  }

  const json payload{
      {"job_id", "train-test"},
      {"base_model_path", model_dir.string()},
      {"dataset_source", dataset_path.string()},
      {"output_root", output_root.string()},
      {"adapter_artifact_path", (output_root / "adapter").string()},
      {"training_config", json{{"dry_run", true}}},
  };
  const naim::hostd::HostdCommandSupport command_support;
  const std::string image = "registry.example/naim/training-runtime:test";
  Expect(
      naim::hostd::HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(
          json{{"training_image", image}}) == image,
      "training image payload override should win");
  setenv("NAIM_TRAINING_IMAGE", "registry.example/naim/training-runtime:env", 1);
  Expect(
      naim::hostd::HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(json::object()) ==
          "registry.example/naim/training-runtime:env",
      "training image env override should be used");
  unsetenv("NAIM_TRAINING_IMAGE");
  Expect(
      naim::hostd::HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(json::object()) ==
          "naim/training-runtime:dev",
      "training image should fall back to dev image");
  const std::string command =
      naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, payload, output_root / "training-job.json", image);

  Expect(Contains(command, " run --detach"),
         "training command should run a supervised container");
  Expect(Contains(command, "--name " + command_support.ShellQuote(
             naim::hostd::HostdTrainingRuntimeCommandSupport::ContainerName(payload))),
         "container launch and redelivery must use the same deterministic name");
  Expect(Contains(command, "NAIM_TRAINING_JOB_ID=train-test"), "training command should pass job id");
  Expect(
      Contains(command, "NAIM_TRAINING_OUTPUT_ROOT=" + output_root.string()),
      "training command should pass output root");
  Expect(Contains(command, model_dir.string() + ":" + model_dir.string() + ":ro"),
         "training command should mount model directory read-only");
  Expect(Contains(command, dataset_dir.string() + ":" + dataset_dir.string() + ":ro"),
         "training command should mount dataset directory read-only");
  Expect(Contains(command, output_root.string() + ":" + output_root.string() + ":rw"),
         "training command should mount output root writable");
  Expect(Contains(command, image), "training command should use selected runtime image");
  Expect(
      Contains(command, "python3 /runtime/training/runner.py --job-file"),
      "training command should invoke the training runner");

  json distributed = payload;
  distributed["training_config"] =
      json{{"gpu_ids", json::array({"GPU-a", "GPU-b"})}};
  const auto distributed_command =
      naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, distributed, output_root / "job.json", image);
  Expect(Contains(distributed_command, "device=GPU-a,GPU-b"),
         "only selected GPUs must be visible");
  Expect(!Contains(distributed_command, "--gpus all"),
         "all-GPU access must not be used");
  Expect(Contains(distributed_command, "--nproc_per_node=2"),
         "two selected GPUs need two ranks");
  json preparation = payload;
  preparation["method"] = "dataset_prepare";
  preparation["base_model_path"] = output_root.string();
  preparation["dataset_source"] = output_root.string();
  preparation["training_config"] = json{{"gpu_ids", json::array()}};
  const auto preparation_command = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, preparation, output_root / "job.json", image);
  Expect(!Contains(preparation_command, "--gpus"), "dataset preparation must not allocate a GPU");
  Expect(!Contains(preparation_command, output_root.string() + ":" + output_root.string() + ":ro"),
         "preparation output must not have duplicate read-only mounts");
  json shared_vocabulary = payload;
  shared_vocabulary["training_config"]["vocabulary_root"] = model_dir.string();
  const auto shared_command = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, shared_vocabulary, output_root / "job.json", image);
  const auto mount = model_dir.string() + ":" + model_dir.string() + ":ro";
  Expect(shared_command.find(mount) == shared_command.rfind(mount),
         "a model and vocabulary in one directory must share one Docker mount");
  try {
    naim::hostd::HostdTrainingRuntimeCommandSupport::ValidatePayload(
        json{{"job_id", "missing-model"}});
    throw std::runtime_error("missing base_model_path should throw");
  } catch (const std::runtime_error& error) {
    Expect(
        std::string(error.what()).find("base_model_path") != std::string::npos,
        "missing base_model_path should be reported");
  }

  std::error_code error;
  fs::remove_all(root, error);
  std::cout << "ok: hostd-training-runtime-command-support\n";
  return 0;
}

#include "app/hostd_training_runtime_command_support.h"

#include <cstdlib>
#include <stdexcept>

namespace naim::hostd {
namespace {

std::string RequiredString(const nlohmann::json& payload, const std::string& key) {
  const std::string value = payload.value(key, std::string{});
  if (value.empty()) {
    throw std::runtime_error("model-training-run payload is missing " + key);
  }
  return value;
}

std::string MountParent(
    const HostdCommandSupport& command_support,
    const std::string& source_path,
    bool read_only) {
  std::filesystem::path path(source_path);
  if (path.empty() || !path.is_absolute()) {
    return {};
  }
  std::error_code error;
  const std::filesystem::path mount_path =
      std::filesystem::is_directory(path, error) && !error ? path : path.parent_path();
  if (mount_path.empty() || !std::filesystem::exists(mount_path, error) || error) {
    return {};
  }
  return " -v " + command_support.ShellQuote(
      mount_path.string() + ":" + mount_path.string() + (read_only ? ":ro" : ":rw"));
}

}  // namespace

void HostdTrainingRuntimeCommandSupport::ValidatePayload(const nlohmann::json& payload) {
  RequiredString(payload, "job_id");
  RequiredString(payload, "base_model_path");
  RequiredString(payload, "dataset_source");
  RequiredString(payload, "output_root");
}

std::string HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(
    const nlohmann::json& payload) {
  std::string image = payload.value("training_image", std::string{});
  if (image.empty()) {
    if (const char* env_image = std::getenv("NAIM_TRAINING_IMAGE");
        env_image != nullptr && std::string(env_image).empty() == false) {
      image = env_image;
    }
  }
  if (image.empty()) {
    image = "naim/training-runtime:dev";
  }
  return image;
}

std::string HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
    const HostdCommandSupport& command_support,
    const nlohmann::json& payload,
    const std::filesystem::path& job_file,
    const std::string& image) {
  ValidatePayload(payload);
  const std::string job_id = payload.value("job_id", std::string{});
  const std::string base_model_path = payload.value("base_model_path", std::string{});
  const std::string dataset_source = payload.value("dataset_source", std::string{});
  const std::string output_root = payload.value("output_root", std::string{});
  const std::filesystem::path output_path(output_root);

  std::string command = command_support.ResolvedDockerCommand() + " run --rm --gpus all";
  command += " -e " + command_support.ShellQuote("NAIM_TRAINING_JOB_ID=" + job_id);
  command += " -e " + command_support.ShellQuote("NAIM_TRAINING_OUTPUT_ROOT=" + output_root);
  command += MountParent(command_support, base_model_path, true);
  command += MountParent(command_support, dataset_source, true);
  command += " -v " +
             command_support.ShellQuote(output_path.string() + ":" + output_path.string() + ":rw");
  command += " " + command_support.ShellQuote(image);
  command += " python3 /runtime/training/runner.py --job-file " +
             command_support.ShellQuote(job_file.string());
  return command;
}

}  // namespace naim::hostd

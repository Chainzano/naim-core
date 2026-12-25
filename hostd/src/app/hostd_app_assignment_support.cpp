#include "naim/host/app/hostd_app_assignment_support.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <semaphore>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

#include "naim/core/node_program.h"
#include "naim/host/app/hostd_training_artifact_publication.h"
#include "naim/host/app/hostd_training_file_cache.h"
#include "naim/host/app/hostd_training_gpu_lease.h"
#include "naim/host/app/hostd_training_progress_support.h"
#include "naim/host/app/hostd_training_group_support.h"
#include "naim/host/app/hostd_training_runtime_command_support.h"
#include "naim/host/app/hostd_training_work_support.h"
#include "naim/host/app/hostd_training_workspace_release.h"
#include "naim/host/state_apply/hostd_training_paths.h"
#include "naim/host/state_apply/hostd_training_storage.h"
#include "naim/planning/compose_renderer.h"
#include "naim/runtime/hugging_face_download.h"
#include "naim/runtime/model_download_staging.h"
#include "naim/runtime/training_publication_control.h"
#include "naim/security/crypto_utils.h"
#include "naim/security/operator_service_token_reader.h"

namespace naim::hostd {

namespace {

bool HasRecoveredTrainingCheckpoint(const nlohmann::json &report) {
  const auto recovery = report.value("checkpoint_recovery", nlohmann::json::object());
  const auto outputs = report.value("outputs", nlohmann::json::object());
  return recovery.value("status", std::string{}) == "verified" &&
      recovery.value("mode", std::string{}) == "full_state" &&
      outputs.is_object() && !outputs.empty() &&
      std::all_of(outputs.begin(), outputs.end(), [](const auto &output) {
        return output.contains("path") && output.at("path").is_string() &&
            output.contains("step") && output.at("step").is_number_integer() &&
            output.at("step").template get<std::int64_t>() > 0 &&
            output.value("kind", std::string{}) == "checkpoint" &&
            output.value("recovery_mode", std::string{}) == "full_state" &&
            output.value("artifact_contract_version", 0) == 2;
      });
}

bool MatchesTrainingResult(const nlohmann::json &report,
                           const std::string &job_id, int assignment_id) {
  return report.is_object() &&
         report.value("assignment_id", nlohmann::json()) == assignment_id &&
         report.value("job_id", nlohmann::json()) == job_id;
}

std::filesystem::path TrainingComputeReport(const std::filesystem::path &output,
                                           int assignment_id) {
  return output / "reports" / ("assignment-" + std::to_string(assignment_id) + ".json");
}

nlohmann::json ReadTrainingReport(const std::filesystem::path &path) {
  std::ifstream input(path);
  return nlohmann::json::parse(input, nullptr, false);
}

void SaveTrainingReport(const std::filesystem::path &path,
                        const nlohmann::json &report) {
  const auto temporary = path.string() + ".tmp";
  std::ofstream file(temporary);
  file << report.dump(2) << '\n';
  file.close();
  if (!file)
    throw std::runtime_error("Cannot retain the training result.");
  std::filesystem::rename(temporary, path);
}

std::filesystem::path ResolveHostdSelfUpdateComposeFile(
    const std::optional<std::string>& hostd_compose_file,
    const std::filesystem::path& hostd_root) {
  std::vector<std::filesystem::path> candidates;
  if (hostd_compose_file.has_value() && !hostd_compose_file->empty()) {
    candidates.emplace_back(*hostd_compose_file);
  }
  candidates.emplace_back(hostd_root / "docker-compose.yml");
  candidates.emplace_back(hostd_root / "docker-compose.yaml");
  candidates.emplace_back(hostd_root / "hostd" / "docker-compose.yml");
  candidates.emplace_back(hostd_root / "hostd" / "docker-compose.yaml");
  candidates.emplace_back("/etc/naim/hostd/docker-compose.yml");
  candidates.emplace_back("/etc/naim-node/hostd/docker-compose.yml");

  std::string checked;
  for (const auto& candidate : candidates) {
    if (!checked.empty()) {
      checked += ", ";
    }
    checked += candidate.string();
    if (std::filesystem::exists(candidate)) {
      return candidate;
    }
  }
  throw std::runtime_error(
      "hostd-self-update compose file does not exist; checked: " + checked);
}

}  // namespace

HostdAppAssignmentSupport::HostdAppAssignmentSupport(const std::string_view program,
                                                     const NodeAgentSettings& settings)
    : program_(program),
      settings_(settings),
      path_support_(),
      runtime_telemetry_support_(),
      local_state_path_support_(),
      local_state_repository_(local_state_path_support_),
      local_runtime_state_support_(
          path_support_,
          local_state_repository_,
          runtime_telemetry_support_),
      command_support_(),
      file_support_(),
      peer_image_support_(command_support_),
      compose_runtime_support_(command_support_, peer_image_support_),
      disk_runtime_support_(command_support_, path_support_, file_support_),
      apply_plan_support_(
          command_support_,
          compose_runtime_support_,
          disk_runtime_support_,
          file_support_),
      post_deploy_support_(command_support_),
      reporting_support_(),
      runtime_http_proxy_(settings.knowledge_token_file),
      model_library_transfer_support_(
          command_support_,
          file_support_,
          reporting_support_,
          settings.hugging_face),
      bootstrap_model_support_factory_(
          path_support_,
          command_support_,
          file_support_,
          reporting_support_,
          settings.hugging_face),
      bootstrap_model_support_(bootstrap_model_support_factory_.Create()),
      display_support_(path_support_),
      apply_support_(
          path_support_,
          apply_plan_support_,
          disk_runtime_support_,
          post_deploy_support_,
          local_state_repository_,
          local_runtime_state_support_,
          bootstrap_model_support_,
          settings.compose),
      observation_support_() {}

nlohmann::json HostdAppAssignmentSupport::TrimManagedDisks(
    const std::optional<std::string>& runtime_root) const {
  const auto result = disk_runtime_support_.TrimManagedDisks(runtime_root);
  return nlohmann::json{
      {"candidates", result.candidates},
      {"trimmed", result.trimmed},
      {"unsupported", result.unsupported},
      {"failed", result.failed},
      {"bytes", result.bytes},
  };
}

naim::DesiredState HostdAppAssignmentSupport::RebaseStateForRuntimeRoot(
    naim::DesiredState state,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root) const {
  return path_support_.RebaseStateForRuntimeRoot(std::move(state), storage_root, runtime_root);
}

nlohmann::json HostdAppAssignmentSupport::BuildAssignmentProgressPayload(
    const std::string& phase,
    const std::string& phase_label,
    const std::string& message,
    int progress_percent,
    const std::string& plane_name,
    const std::string& node_name) const {
  return reporting_support_.BuildAssignmentProgressPayload(
      phase,
      phase_label,
      message,
      progress_percent,
      plane_name,
      node_name);
}

void HostdAppAssignmentSupport::PublishAssignmentProgress(
    HostdBackend* backend,
    const std::optional<int>& assignment_id,
    const nlohmann::json& progress) const {
  reporting_support_.PublishAssignmentProgress(backend, assignment_id, progress);
}

std::vector<std::string> HostdAppAssignmentSupport::ParseTaggedCsv(
    const std::string& tagged_message,
    const std::string& tag) const {
  return reporting_support_.ParseTaggedCsv(tagged_message, tag);
}

naim::HostObservation HostdAppAssignmentSupport::BuildObservedStateSnapshot(
    const std::string& node_name,
    const std::string& storage_root,
    const std::string& state_root,
    naim::HostObservationStatus status,
    const std::string& status_message,
    const std::optional<int>& assignment_id) const {
  return observation_support_.BuildObservedStateSnapshot(
      node_name,
      storage_root,
      state_root,
      status,
      status_message,
      assignment_id);
}

HostdServiceProcessSnapshot HostdAppAssignmentSupport::CaptureServiceHostPids(
    const std::vector<std::string>& service_names,
    const std::string& state_root, const std::string& node_name,
    const std::string& plane_name) const {
  return reporting_support_.CaptureServiceHostPids(service_names, state_root, node_name, plane_name);
}

bool HostdAppAssignmentSupport::VerifyEvictionAssignment(
    const naim::DesiredState& desired_state,
    const std::string& node_name,
    const std::string& state_root,
    const std::string& tagged_message,
    const HostdServiceProcessSnapshot& expected_victim_host_pids) const {
  return reporting_support_.VerifyEvictionAssignment(
      desired_state,
      node_name,
      state_root,
      tagged_message,
      expected_victim_host_pids);
}

void HostdAppAssignmentSupport::ApplyDesiredNodeState(
    const naim::DesiredState& desired_node_state,
    const std::string& artifacts_root,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    ComposeMode compose_mode,
    const std::string& source_label,
    const std::optional<int>& desired_generation,
    const std::optional<int>& assignment_id,
    HostdBackend* backend) const {
  apply_support_.ApplyDesiredNodeState(
      desired_node_state,
      artifacts_root,
      storage_root,
      runtime_root,
      state_root,
      compose_mode,
      source_label,
      desired_generation,
      assignment_id,
      backend,
      [&](const std::string& phase,
          const std::string& title,
          const std::string& detail,
          int percent,
          const std::string& plane_name,
          const std::string& node_name) {
        PublishAssignmentProgress(
            backend,
            assignment_id,
            BuildAssignmentProgressPayload(
                phase,
                title,
                detail,
                percent,
                plane_name,
                node_name));
      });
}

void HostdAppAssignmentSupport::AdoptDesiredNodeState(
    const naim::DesiredState& desired_node_state,
    const std::string& artifacts_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root,
    const std::optional<int>& desired_generation) const {
  apply_support_.AdoptDesiredNodeState(
      desired_node_state,
      artifacts_root,
      runtime_root,
      state_root,
      desired_generation);
}

bool HostdAppAssignmentSupport::DownloadModelLibraryArtifacts(
    const nlohmann::json& payload,
    const std::string& node_name,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  const std::vector<std::string> source_urls =
      payload.value("source_urls", std::vector<std::string>{});
  const std::vector<std::string> target_paths =
      payload.value("target_paths", std::vector<std::string>{});
  if (source_urls.empty()) {
    throw std::runtime_error("model-library-download payload is missing source_urls");
  }
  if (source_urls.size() != target_paths.size()) {
    throw std::runtime_error("model-library-download payload source_urls/target_paths mismatch");
  }

  const auto root = payload.at("target_root").get<std::string>();
  if (!naim::ModelDownloadRootAllowed(root))
    throw std::runtime_error("Model download root is not allowed.");
  for (const auto& url : source_urls) {
    if (!naim::ModelDownloadSourceAllowed(url))
      throw std::runtime_error("Model download source is not allowed.");
  }
  for (const auto& target : target_paths) {
    if (!naim::ModelDownloadWithinRoot(target, root)) {
      throw std::runtime_error("Model destination is outside the download root.");
    }
  }

  // The operator can stop the job before this worker starts it.
  if (assignment_id.has_value() && !backend->MayContinueModelDownload(*assignment_id)) {
    return false;
  }

  const std::string transport =
      payload.value("transport", std::string(naim::kHuggingFaceXetTransport));
  if (!naim::IsModelDownloadTransport(transport)) {
    throw std::runtime_error("model-library-download payload has an unknown transport");
  }
  std::uintmax_t aggregate_prefix = 0;
  std::optional<std::uintmax_t> aggregate_total = std::uintmax_t{0};
  for (std::size_t index = 0; index < source_urls.size(); ++index) {
    if (transport != naim::kHuggingFaceHttpTransport &&
        naim::BuildHuggingFaceDownloadPlan(source_urls[index], target_paths[index])
            .has_value() &&
        naim::FindHuggingFaceCli(settings_.hugging_face).has_value()) {
      aggregate_total = std::nullopt;
      break;
    }
    const auto& source_url = source_urls[index];
    const auto size = model_library_transfer_support_.ProbeContentLength(source_url);
    if (!size.has_value()) {
      aggregate_total = std::nullopt;
      break;
    }
    *aggregate_total += *size;
  }

  for (std::size_t index = 0; index < source_urls.size(); ++index) {
    if (!model_library_transfer_support_.DownloadFileWithProgress(
            source_urls[index],
            target_paths[index],
            backend,
            assignment_id,
            payload.value("job_id", std::string("model-library")),
            node_name,
            index,
            source_urls.size(),
            aggregate_prefix,
            aggregate_total,
            transport,
            true)) {
      return false;
    }
    if (const auto size =
            model_library_transfer_support_.FileSizeIfExists(target_paths[index]);
        size.has_value()) {
      aggregate_prefix += *size;
    }
  }
  return true;
}

void HostdAppAssignmentSupport::RunModelTrainingJob(
    const nlohmann::json& payload,
    const std::string& node_name,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (backend == nullptr || !assignment_id.has_value()) {
    throw std::runtime_error("model-training-run requires a controller assignment");
  }
  TrainingAssignmentActivity activity(*assignment_id);
  HostdTrainingRuntimeCommandSupport::ValidatePayload(payload);
  nlohmann::json job = payload;
  job["assignment_id"] = *assignment_id;
  job["node_name"] = node_name;

  const std::filesystem::path output_path(
      job.at("output_root").get<std::string>());
  std::filesystem::create_directories(output_path);
  const bool publication_only = job.value("publication_only", false);
  if (!publication_only && job.contains("result_finalization_image")) {
    // This path cannot start or reactivate a GPU container. The Controller
    // retries the original failed assignment with a checked helper image.
    const auto name = HostdTrainingRuntimeCommandSupport::ContainerName(job);
    const auto state = nlohmann::json::parse(
        command_support_.RunCommandCapture(
            command_support_.ResolvedDockerCommand() +
            " inspect --format '{{json .State}}' " +
            command_support_.ShellQuote(name) + " 2>/dev/null"),
        nullptr, false);
    if (state.is_object() && state.value("Running", true))
      throw std::runtime_error(
          "Stop and reconcile the GPU execution before result verification.");
    auto report = VerifyModelTrainingResult(job, true);
    auto session = backend->NewPublicationSession();
    FinalizeModelTrainingJob(job, node_name, session ? session.get() : backend,
                             *assignment_id, std::move(report), 0);
    return;
  }
  const std::string docker = command_support_.ResolvedDockerCommand();
  const std::string name =
      HostdTrainingRuntimeCommandSupport::ContainerName(job);
  if (!publication_only &&
      command_support_.RunCommandOk(docker + " inspect " +
                                    command_support_.ShellQuote(name) +
                                    " >/dev/null 2>&1")) {
    return; // Monitor the existing assignment before any input preparation.
  }
  const auto computation_report = TrainingComputeReport(output_path, *assignment_id);
  if (publication_only || std::filesystem::exists(computation_report)) {
    auto report = ReadTrainingReport(computation_report);
    const auto job_id = job.at("job_id").get<std::string>();
    if (!MatchesTrainingResult(report, job_id, *assignment_id))
      throw std::runtime_error(
          "The retained training result is missing or belongs to different work.");
    const auto status = report.value("status", std::string{});
    if (status != "completed" && status != "stopped" &&
        !(status == "failed" && HasRecoveredTrainingCheckpoint(report)))
      throw std::runtime_error(
          "The finished compute attempt has no publishable result. "
          "Resume with a new assignment.");
    FinalizeModelTrainingJob(job, node_name, backend, *assignment_id,
                             std::move(report), 0);
    return;
  }
  const bool training_group = job.contains("training_group");
  if (training_group) {
    const auto trusted_image = HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(job);
    // Verify the profiles and the installed image before preparing inputs or
    // activating the GPU lease. Do not fetch it on a controller request.
    (void)TrainingGroupDockerOptions(command_support_, job, trusted_image);
    if (!command_support_.RunCommandOk(docker + " image inspect " +
                                       command_support_.ShellQuote(trusted_image) +
                                       " >/dev/null 2>&1"))
      throw std::runtime_error("Install the trusted training group image locally before launch.");
  }
  const TrainingPaths paths(job.at("_training_path_context"));
  auto next_preparation_control = std::chrono::steady_clock::time_point::min();
  const auto preparation_may_continue = [&] {
    const auto now = std::chrono::steady_clock::now();
    if (now < next_preparation_control)
      return true;
    const bool allowed =
        backend->MayContinueTrainingPublication(*assignment_id);
    next_preparation_control = now + std::chrono::seconds(1);
    return allowed;
  };
  const auto report_storage_wait = [&](std::uintmax_t available,
                                       std::uintmax_t required) {
    auto progress = BuildAssignmentProgressPayload(
        "waiting_for_storage", "Waiting for storage",
        "Waiting for storage: " + std::to_string(available / (1024 * 1024)) +
            " MiB available; " + std::to_string(required / (1024 * 1024)) +
            " MiB required. This action will continue automatically.",
        5, "training:" + job.at("job_id").get<std::string>(), node_name);
    progress["available_bytes"] = available;
    progress["required_bytes"] = required;
    progress["job_id"] = job.at("job_id");
    PublishAssignmentProgress(backend, assignment_id, progress);
  };
  MaterializeTrainingArtifactFiles(
      job, node_name,
      [&](const std::string &source_node, const std::filesystem::path &source,
          const std::filesystem::path &target, const std::string &sha) {
        if (!preparation_may_continue())
          throw std::runtime_error("Input preparation was stopped.");
        if (source_node == node_name) {
          // Resolve canonical same-node storage outside container bind mounts.
          (void)paths.StorageRelative(source);
          paths.ValidateOutput(target);
          if (std::filesystem::is_symlink(source) ||
              !std::filesystem::is_regular_file(source))
            throw std::runtime_error(
                "The canonical input is not a regular file.");
          if (!std::filesystem::exists(target))
            std::filesystem::create_hard_link(source, target);
          if (std::filesystem::is_symlink(target) ||
              naim::ComputeFileSha256Hex(target.string()) != sha)
            throw std::runtime_error("The canonical input checksum changed.");
        } else {
          bootstrap_model_support_.AcquireStorageArtifact(
              source_node, source.string(), target.string(), sha, node_name,
              backend, assignment_id);
        }
      },
      [&](const std::string &source_node,
          const std::vector<naim::storage::BatchFile> &files) {
        if (source_node != node_name) {
          bootstrap_model_support_.AcquireStorageArtifactFiles(
              files, source_node, node_name, backend, assignment_id,
              preparation_may_continue);
        } else
          for (const auto &file : files) {
            if (!preparation_may_continue())
              throw std::runtime_error("Input preparation was stopped.");
            (void)paths.StorageRelative(file.relative_path);
            paths.ValidateOutput(file.source);
            const std::filesystem::path source(file.relative_path);
            if (std::filesystem::is_symlink(source) ||
                !std::filesystem::is_regular_file(source))
              throw std::runtime_error(
                  "The canonical input is not a regular file.");
            if (!std::filesystem::exists(file.source))
              std::filesystem::create_hard_link(source, file.source);
            if (std::filesystem::is_symlink(file.source) ||
                std::filesystem::file_size(file.source) != file.size_bytes ||
                naim::ComputeFileSha256Hex(file.source.string()) != file.sha256)
              throw std::runtime_error("The canonical input checksum changed.");
          }
      },
      preparation_may_continue, report_storage_wait);
  PrepareNativeTrainingArtifactView(job, preparation_may_continue);
  const auto config = job.value("training_config", nlohmann::json::object());
  if (config.contains("gpu_budget_path")) {
    const std::filesystem::path budget = config.at("gpu_budget_path").get<std::string>();
    if (!budget.is_absolute() || budget.parent_path() == "/")
      throw std::runtime_error("GPU budget ledger requires an absolute non-root directory");
    paths.ValidateMount(budget.parent_path());
    std::filesystem::create_directories(budget.parent_path());
  }
  for (const auto &reference : config.value("executor_archives", nlohmann::json::array())) {
    const std::filesystem::path cache = reference.at("cache_root").get<std::string>();
    if (!cache.is_absolute() || cache.lexically_normal() == "/")
      throw std::runtime_error("artifact cache must use an absolute non-root directory");
    paths.ValidateMount(cache);
    std::filesystem::create_directories(cache);
    bootstrap_model_support_.AcquireStorageArtifact(reference.at("storage_node_name"), reference.at("archive_path"),
        (cache / "artifact.tar").string(), reference.at("archive_sha256"), node_name, backend, assignment_id);
  }
  if (config.contains("model_artifact")) {
    const auto& reference=config.at("model_artifact");
    const std::filesystem::path cache=config.at("model_cache_root").get<std::string>();
    if(!cache.is_absolute() || cache.lexically_normal()=="/")throw std::runtime_error("model cache must be an absolute non-root path");
    paths.ValidateMount(cache);
    std::filesystem::create_directories(cache);
    bootstrap_model_support_.AcquireStorageArtifact(reference.at("storage_node_name").get<std::string>(), reference.at("archive_path").get<std::string>(),
        (cache/"model.tar").string(), reference.at("archive_sha256").get<std::string>(),node_name,backend,assignment_id);
  }
  if (config.contains("dataset_artifact")) {
    const auto& source = config.at("dataset_artifact");
    const std::filesystem::path cache = config.at("dataset_root").get<std::string>();
    if (!cache.is_absolute() || cache.lexically_normal() == "/")
      throw std::runtime_error("dataset cache must be an absolute non-root path");
    paths.ValidateMount(cache);
    std::filesystem::create_directories(cache);
    if (!HasPreparedTrainingDataset(cache, source.at("manifest_sha256"))) {
      bootstrap_model_support_.AcquireStorageArtifact(
          source.at("storage_node_name").get<std::string>(),
          source.at("archive_path").get<std::string>(),
          (cache / "dataset.tar").string(),
          source.at("archive_sha256").get<std::string>(), node_name, backend,
          assignment_id);
    }
  }
  for (const auto& source : config.value("dataset_sources", nlohmann::json::array())) {
    const auto cache_text = source.value("cache_root", std::string{});
    if (cache_text.empty()) continue;
    const std::filesystem::path cache(cache_text);
    if (!cache.is_absolute() || cache.lexically_normal() == "/")
      throw std::runtime_error("source cache must be an absolute non-root path");
    paths.ValidateMount(cache);
    std::filesystem::create_directories(cache);
    const auto& reference = source.at("dataset_artifact");
    if (!HasPreparedTrainingDataset(cache, reference.at("manifest_sha256"))) {
      bootstrap_model_support_.AcquireStorageArtifact(
          reference.at("storage_node_name").get<std::string>(),
          reference.at("archive_path").get<std::string>(),
          (cache / "dataset.tar").string(),
          reference.at("archive_sha256").get<std::string>(), node_name, backend,
          assignment_id);
    }
  }
  for (const auto &key : {"base_model_path", "dataset_source"}) {
    if (std::string(key) == "dataset_source" && config.contains("dataset_artifact")) continue;
    if (!std::filesystem::exists(job.at(key).get<std::string>())) {
      throw std::runtime_error(
          std::string("training input does not exist on node: ") + key);
    }
  }
  WaitForTrainingStorageSpace(
      config.value("min_free_disk_bytes",
                   std::uintmax_t{5ULL * 1024 * 1024 * 1024}),
      [&] { return std::filesystem::space(output_path).available; },
      preparation_may_continue, report_storage_wait);
  const std::filesystem::path job_file =
      output_path /
      ("training-job-" + std::to_string(*assignment_id) + ".json");
  std::optional<std::uint64_t> available_host_mib;
#ifdef __linux__
  {
    std::ifstream memory("/proc/meminfo");
    std::string line;
    while (std::getline(memory, line)) {
      std::istringstream values(line);
      std::string name;
      std::uint64_t kib = 0;
      if (values >> name >> kib && name == "MemAvailable:") {
        available_host_mib = kib / 1024;
        break;
      }
    }
  }
#endif
  const auto minimum_host = config.value("min_free_host_mib", std::uint64_t{0});
  if (minimum_host && available_host_mib && *available_host_mib < minimum_host)
    throw std::runtime_error("insufficient host RAM: " + std::to_string(*available_host_mib) +
                             " MiB available, " + std::to_string(minimum_host) + " MiB required");
  nlohmann::json canonical_devices = nlohmann::json::array();
  std::vector<unsigned int> rocm_render_minors;
  const bool dry_run = config.value("dry_run", false);
  const bool rocm = job.value("training_gpu_backend", "") == "rocm";
  const auto selected_devices = config.value("gpu_ids", nlohmann::json::array());
  if (!dry_run && rocm && !selected_devices.empty()) {
    rocm_render_minors = HostdTrainingRuntimeCommandSupport::AdmitRocmDevices(
        config, available_host_mib);
    // Reserve by physical render node for both numeric and Vulkan selectors.
    for (const auto minor : rocm_render_minors)
      canonical_devices.push_back("/dev/dri/renderD" + std::to_string(minor));
  } else if (!dry_run) {
    for (const auto& id : selected_devices) {
      const auto free_text = command_support_.Trim(command_support_.RunCommandCapture(
          "nvidia-smi -i " + command_support_.ShellQuote(id.get<std::string>()) +
              " --query-gpu=uuid,memory.free,name "
              "--format=csv,noheader,nounits 2>/dev/null"));
      const auto separator = free_text.find(',');
      if (separator == std::string::npos)
        throw std::runtime_error("selected training GPU memory could not be read");
      const auto free_value = command_support_.Trim(free_text.substr(separator + 1));
      const bool shared_memory =
          HostdTrainingRuntimeCommandSupport::UsesSharedGpuMemory(free_text);
      const auto minimum_gpu = config.value("min_free_gpu_mib", std::uint64_t{4096});
      if (shared_memory) {
        if (!available_host_mib || *available_host_mib < minimum_gpu + minimum_host)
          throw std::runtime_error("selected shared-memory GPU has "
                                   "insufficient available system RAM");
      } else if (free_value.empty() || !std::isdigit(static_cast<unsigned char>(free_value.front())) || std::stoull(free_value) < minimum_gpu)
        throw std::runtime_error("selected training GPU has insufficient free memory");
      canonical_devices.push_back(command_support_.Trim(free_text.substr(0, separator)));
    }
  }
  int list_status = 0;
  const auto used_devices = command_support_.RunCommandCapture(docker + " ps --filter " +
      command_support_.ShellQuote("label=naim.training.node=" + node_name) +
      " --format " + command_support_.ShellQuote("{{.Label \"naim.training.gpu_ids\"}}"),
      &list_status);
  if (list_status != 0 && (training_group || !rocm_render_minors.empty()))
    throw std::runtime_error("Cannot check training GPU reservations.");
  for (const auto& id : canonical_devices) {
    std::istringstream rows(used_devices);
    std::string row;
    while (std::getline(rows, row)) {
      std::istringstream devices(row);
      std::string used;
      while (std::getline(devices, used, ',')) {
        if (used == id.get<std::string>()) throw std::runtime_error("selected GPU already has an active training run");
      }
    }
  }
  if (!config.value("dry_run", false)) job["training_config"]["gpu_ids"] = canonical_devices;
  const std::string image =
      HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(job);
  if (config.contains("gpu_lease_id")) {
    // Check runtime support without GPU access before activation. A group
    // can use only an image that is already installed on this host.
    if (image.find("@sha256:") == std::string::npos)
      throw std::runtime_error(
          "GPU leases require an immutable Training image.");
    if (!training_group && !command_support_.EnsureDockerImage(docker, image))
      throw std::runtime_error(
          "Cannot acquire the pinned Training image before GPU allocation.");
    const auto pull = training_group ? " --pull=never" : "";
    if (!command_support_.RunCommandOk(
            docker + " run --rm" + pull + " --runtime=runc --network none "
                     "-e NVIDIA_VISIBLE_DEVICES=void -e CUDA_VISIBLE_DEVICES= "
                     "--entrypoint python3 " +
            command_support_.ShellQuote(image) + " -c " +
            command_support_.ShellQuote(
                "from pathlib import Path; assert "
                "Path('/runtime/training/lease_watchdog.py').is_file()")))
      throw std::runtime_error(
          "Update this Training image to support GPU lease deadlines.");
    PrepareTrainingGpuLaunch(job, node_name, *assignment_id);
    ActivateTrainingGpuLease(job, node_name, *backend, *assignment_id);
  }
  job["hostd_started_unix"] =
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  {
    std::ofstream out(job_file, std::ios::binary | std::ios::trunc);
    if (!out)
      throw std::runtime_error("cannot write training job file");
    out << job.dump(2) << "\n";
    if (!out)
      throw std::runtime_error("cannot save the Training lease deadline");
  }
  const auto command =
      HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support_, job, job_file, image, false, false,
          rocm_render_minors);
  if (config.contains("gpu_lease_id"))
    MarkTrainingGpuLaunchRequested(job, node_name, *assignment_id);
  if (!command_support_.RunCommandOk(command)) {
      throw std::runtime_error("training container could not start");
  }

  backend->UpdateHostAssignmentProgress(
      *assignment_id,
      nlohmann::json{
          {"phase", "starting"},
          {"job_id", job.at("job_id")},
          {"node_name", node_name},
          {"image", image},
          {"gpu_ids", config.value("gpu_ids", nlohmann::json::array())}});
}

nlohmann::json HostdAppAssignmentSupport::ControlModelTrainingJob(
    const nlohmann::json &payload) const {
  const auto output =
      std::filesystem::path(payload.at("output_root").get<std::string>());
  if (!output.is_absolute() || output.lexically_normal() == "/") {
    throw std::runtime_error("invalid training control output path");
  }
  if (payload.value("action", std::string{}) == "inspect_workspace")
    return InspectTrainingWorkspace(payload);
  if(payload.value("action",std::string{})=="reconcile") {
    auto identity=payload;identity["node_name"]=payload.at("node_name");
    const auto docker=command_support_.ResolvedDockerCommand();
    if(!command_support_.RunCommandOk(docker+" info >/dev/null 2>&1"))throw std::runtime_error("Docker state is unavailable; execution cannot be reconciled");
    const auto state=nlohmann::json::parse(command_support_.RunCommandCapture(docker+" inspect --format '{{json .State}}' "+command_support_.ShellQuote(HostdTrainingRuntimeCommandSupport::ContainerName(identity))+" 2>/dev/null"),nullptr,false);
    nlohmann::json probe={{"job_id",payload.at("job_id")},{"assignment_id",payload.at("assignment_id")},{"running",state.is_object()&&state.value("Running",false)}};
    if(probe["running"].get<bool>()){probe["state"]="running";return probe;}
    const auto report_path=output/"training-report.json";nlohmann::json report;
    {std::ifstream file(report_path);if(file)file>>report;}
    if(report.is_object()&&report.value("job_id",std::string{})==payload.at("job_id").get<std::string>()&&report.value("assignment_id",-1)==payload.at("assignment_id")) {
      probe["state"]="finished";probe["report"]=report;
    }else probe["state"]=state.is_object()?"exited":"absent";
    return probe;
  }
  std::filesystem::create_directories(output);
  const auto temporary = output / "control.json.tmp";
  {
    std::ofstream out(temporary);
    if (!out)
      throw std::runtime_error("cannot write training control");
    out << payload.dump() << "\n";
  }
  std::filesystem::rename(temporary, output / "control.json");
  return nlohmann::json::object();
}

nlohmann::json HostdAppAssignmentSupport::PrepareControllerCheckInputs(
    const nlohmann::json &payload, const std::string &node_name,
    HostdBackend *backend, int assignment_id) const {
  using Json = nlohmann::json;
  if (!backend || assignment_id <= 0)
    throw std::runtime_error("Use the assigned worker for controller inputs.");
  TrainingPaths(payload.at("_training_path_context"))
      .ValidateOutput(payload.at("output_root").get<std::string>());
  auto next_control = std::chrono::steady_clock::time_point::min();
  const auto may_continue = [&] {
    const auto now = std::chrono::steady_clock::now();
    if (now < next_control) return true;
    next_control = now + std::chrono::seconds(5);
    return backend->ExchangeControllerCheck(node_name,
        {{"action", "continue"}, {"assignment_id", assignment_id}})
        .value("continue", false);
  };
  if (!may_continue()) throw std::runtime_error("The source input copy was stopped.");
  const auto &artifacts = payload.at("sources").at("artifacts");
  Json references = Json::array();
  Json inputs = payload.at("sources").at("inputs");
  for (const auto &[sha, artifact] : artifacts.items()) {
    const auto grant = backend->ExchangeControllerCheck(node_name,
        {{"action", "file_ticket"}, {"assignment_id", assignment_id}, {"sha256", sha}});
    if (grant.at("artifact") != artifact ||
        grant.at("requester_kind") != "controller" || grant.at("source_paths").size() != 2)
      throw std::runtime_error("The source file grant differs from the selected input.");
    references.push_back({{"sha256", sha}, {"manifest_sha256", artifact.at("manifest_sha256")},
        {"storage_node_name", grant.at("source_node_name")},
        {"payload_source_path", grant.at("source_paths")[0]},
        {"manifest_source_path", grant.at("source_paths")[1]},
        {"payload_kind", artifact.at("storage_publication").at("payload_kind")},
        {"target_root", payload.at("output_root").get<std::string>() + "/inputs/" + sha}});
  }
  std::function<void(Json &)> mark = [&](Json &value) {
    if (value.is_object() && value.contains("artifact_contract_version"))
      value["transfer"] = {{"type", "files-v2"}};
    if (value.is_array() || value.is_object())
      for (auto &child : value) if (child.is_object() || child.is_array()) mark(child);
  };
  mark(inputs);
  Json job = {{"output_root", payload.at("output_root")},
              {"_training_path_context", payload.at("_training_path_context")},
              {"training_config", {{"executor_inputs", inputs}, {"executor_files", references}}}};
  MaterializeTrainingArtifactFiles(
      job, node_name,
      [&](const auto &source_node, const auto &source, const auto &target,
          const auto &sha) {
        if (!may_continue())
          throw std::runtime_error("The source input copy was stopped.");
        const Json *selected = nullptr;
        for (const auto &reference : references) {
          const auto root = std::filesystem::path(reference.at("target_root").get<std::string>());
          const auto relative = target.lexically_relative(root);
          if (!relative.empty() && !relative.is_absolute() && *relative.begin() != "..") {
            selected = &reference;
            break;
          }
        }
        if (!selected)
          throw std::runtime_error("The requested file has no selected input.");
        const auto id = selected->at("sha256").get<std::string>();
        StorageDownloadGrant download;
        download.may_continue = may_continue;
        download.ticket = [&] {
          return backend->ExchangeControllerCheck(node_name,
              {{"action", "file_ticket"}, {"assignment_id", assignment_id}, {"sha256", id}});
        };
        bootstrap_model_support_.AcquireStorageArtifact(source_node, source.string(),
            target.string(), sha, node_name, backend, assignment_id, &download);
      },
      [&](const std::string &source_node,
          const std::vector<naim::storage::BatchFile> &files) {
        const Json *selected = nullptr;
        for (const auto &reference : references) {
          const auto root = std::filesystem::path(
              reference.at("target_root").get<std::string>());
          const auto relative = files.front().source.lexically_relative(root);
          if (!relative.empty() && !relative.is_absolute() &&
              *relative.begin() != "..") {
            selected = &reference;
            break;
          }
        }
        if (!selected)
          throw std::runtime_error("The input batch has no selected source.");
        StorageDownloadGrant download;
        download.may_continue = may_continue;
        download.ticket = [&] {
          return backend->ExchangeControllerCheck(
              node_name, {{"action", "file_ticket"},
                          {"assignment_id", assignment_id},
                          {"sha256", selected->at("sha256")}});
        };
        bootstrap_model_support_.AcquireStorageArtifactFiles(
            files, source_node, node_name, backend, assignment_id, may_continue,
            &download);
      });
  if (!may_continue()) throw std::runtime_error("The source input copy was stopped.");
  Json copies = Json::object();
  std::function<void(const Json &)> collect = [&](const Json &value) {
    if (value.is_object() && value.contains("artifact_contract_version")) {
      Json copy = Json::object();
      for (const auto *key : {"path", "path_kind", "node_name", "manifest_path", "manifest_sha256", "manifest_relative_path"})
        copy[key] = value.at(key);
      copies[value.at("sha256").get<std::string>()] = copy;
    }
    if (value.is_object() || value.is_array())
      for (const auto &child : value) if (child.is_object() || child.is_array()) collect(child);
  };
  collect(job.at("training_config").at("executor_inputs"));
  return {{"assignment_id", assignment_id}, {"source_controller", payload.at("source_controller")},
          {"spec_sha256", payload.at("spec_sha256")}, {"copies", copies}};
}

nlohmann::json HostdAppAssignmentSupport::ReleaseModelTrainingFiles(
    const nlohmann::json &payload, const std::string &node_name,
    HostdBackend *backend, int assignment_id) const {
  using Json = nlohmann::json;
  const auto plan = payload.at("plan");
  if (!backend || assignment_id <= 0 || plan.at("node_name") != node_name)
    throw std::runtime_error(
        "Use an authorized release assignment for this worker.");
  auto next_check = std::chrono::steady_clock::time_point::min();
  const auto may_continue = [&] {
    const auto now = std::chrono::steady_clock::now();
    if (now < next_check)
      return true;
    next_check = now + std::chrono::seconds(5);
    return backend->UpdateHostAssignmentProgress(assignment_id,
                                                 {{"lease_only", true}});
  };
  const auto check = [&] {
    if (!may_continue())
      throw std::runtime_error("The release was stopped. Files were retained.");
  };
  if (plan.value("cache_trim", false))
    return TrimTrainingFileCache(payload, may_continue);
  const auto docker = command_support_.ResolvedDockerCommand();
  TrainingFileReleaseIO io;
  std::ifstream mountinfo("/proc/self/mountinfo");
  io.supervisor_container_id = TrainingSupervisorContainerId(mountinfo);
  io.inspect_containers = [&] {
    check();
    int status = -1;
    const auto ids =
        command_support_.RunCommandCapture(docker + " ps -aq", &status);
    if (status != 0)
      throw std::runtime_error(
          "Docker state is unavailable. Workspace files were retained.");
    std::istringstream lines(ids);
    std::string id,
        command = docker + " inspect --format " +
                  command_support_.ShellQuote(
                      "{\"id\":{{json .Id}},\"mounts\":{{json "
                      ".Mounts}},\"state\":{{json .State}},\"labels\":{{json "
                      ".Config.Labels}}}");
    std::size_t count = 0;
    while (std::getline(lines, id)) {
      if (id.empty())
        continue;
      if (++count > 4096 || id.size() < 12 || id.size() > 64 ||
          !std::all_of(id.begin(), id.end(), [](char c) {
            return (c >= 'a' && c <= 'f') || (c >= '0' && c <= '9');
          }))
        throw std::runtime_error("Docker returned an invalid container list.");
      command += " " + command_support_.ShellQuote(id);
    }
    Json result = Json::array();
    if (!count)
      return result;
    const auto bytes = command_support_.RunCommandCapture(command, &status);
    if (status != 0)
      throw std::runtime_error("Docker inspection changed. Retry release after "
                               "its state is stable.");
    std::istringstream entries(bytes);
    while (std::getline(entries, id))
      if (!id.empty())
        result.push_back(Json::parse(id));
    if (result.size() != count)
      throw std::runtime_error(
          "Docker inspection did not cover every container.");
    return result;
  };
  if (plan.contains("cleanup_id")) {
    io.verify_outputs = check;
    return CleanupTrainingArtifactFiles(payload, io);
  }
  const auto output =
      std::filesystem::path(plan.at("output_root").get<std::string>());
  const auto records =
      std::filesystem::path(payload.at("_training_path_context")
                                .at("storage_root")
                                .get<std::string>()) /
      plan.at("records_relative_root").get<std::string>();
  const auto target = plan.at("storage_node_name").get<std::string>();
  io.remove_container = [&](const std::string &id) {
    check();
    if (!command_support_.RunCommandOk(
            docker + " rm " + command_support_.ShellQuote(id) + " >/dev/null"))
      throw std::runtime_error(
          "The completed Training container could not be removed.");
  };
  io.publish = [&](const std::filesystem::path &source,
                   const std::string &relative, const std::string &sha,
                   std::uintmax_t size) {
    check();
    if (target == node_name) {
      const auto record_relative = source.lexically_relative(records);
      const bool retained_record = !record_relative.empty() &&
                                   !record_relative.is_absolute() &&
                                   *record_relative.begin() != "..";
      auto local = Json{
          {"output_root", retained_record ? records.string() : output.string()},
          {"_training_path_context", payload.at("_training_path_context")}};
      PublishTrainingFileLocally(local, source, relative, sha, size);
    } else {
      StorageUploadOptions options;
      options.expected_sha256 = sha;
      options.may_continue = may_continue;
      std::string failure;
      if (!bootstrap_model_support_.UploadStorageArtifact(
              source.string(), target, relative, node_name, backend,
              assignment_id, options, &failure))
        throw std::runtime_error(
            failure.empty() ? "The retained file was not verified on storage."
                            : failure);
    }
  };
  io.verify_outputs = [&] {
    check();
    Json report, original;
    {
      std::ifstream file(output / "training-report.json");
      file >> report;
    }
    {
      std::ifstream file(
          output / ("training-job-" +
                    std::to_string(plan.at("source_assignment_id").get<int>()) +
                    ".json"));
      file >> original;
    }
    if (report.at("job_id") != plan.at("job_id") ||
        report.at("assignment_id") != plan.at("source_assignment_id") ||
        naim::ComputeSha256Hex(report.dump()) !=
            plan.at("source_report_sha256").get<std::string>() ||
        original.at("job_id") != plan.at("job_id") ||
        original.at("assignment_id") != plan.at("source_assignment_id") ||
        original.at("output_root") != plan.at("output_root"))
      throw std::runtime_error(
          "The saved worker results differ from the release plan.");
    original["_training_path_context"] = payload.at("_training_path_context");
    TrainingStorageVerifier verify;
    if (target != node_name)
      verify = [&](const std::vector<TrainingStorageFile> &files) {
        bootstrap_model_support_.VerifyStorageArtifactFiles(
            files, target, node_name, backend, assignment_id, may_continue);
      };
    auto publication =
        TrainingWorkspacePublicationReport(original, plan, report);
    PublishTrainingArtifactFiles(original, target, publication, io.publish,
                                 verify);
  };
  return ReleaseTrainingWorkspace(payload, io);
}

void HostdAppAssignmentSupport::RenewModelTrainingJobLeases(
    const std::string&, HostdBackend* backend) const {
  const auto command =
      command_support_.ResolvedDockerCommand() + " ps -a --filter " +
      command_support_.ShellQuote("label=naim.training.assignment") +
      " --format " +
      command_support_.ShellQuote("{{.Label \"naim.training.assignment\"}}");
  auto active = TrainingAssignmentActivity::Active();
  std::istringstream assignments(command_support_.RunCommandCapture(command));
  std::string id;
  while (std::getline(assignments, id))
    if (!id.empty())
      active.insert(std::stoi(id));
  if (active.empty())
    return;
  // A long publication must not hold the same transport as its keepalive.
  auto session = backend->NewPublicationSession();
  auto *renewal = session ? session.get() : backend;
  for (const auto assignment : active)
    renewal->UpdateHostAssignmentProgress(assignment,
                                          nlohmann::json{{"lease_only", true}});
}

void HostdAppAssignmentSupport::ReconcileModelTrainingJobs(
    const std::string &node_name, HostdBackend *backend) const {
  ReconcileModelTrainingJobsImpl(node_name, backend, true);
}

void HostdAppAssignmentSupport::ObserveModelTrainingJobProgress(
    const std::string &node_name, HostdBackend *backend) const {
  ReconcileModelTrainingJobsImpl(node_name, backend, false);
}

void HostdAppAssignmentSupport::ReconcileModelTrainingJobsImpl(
    const std::string &node_name, HostdBackend *backend, bool finalize) const {
  static std::mutex progress_mutex;
  const std::string docker = command_support_.ResolvedDockerCommand();
  std::istringstream names(command_support_.RunCommandCapture(
      docker + " ps -a --filter " +
      command_support_.ShellQuote("label=naim.training.node=" + node_name) +
      " --format '{{.Names}}'"));
  const auto publication_limit =
      naim::storage::BatchLimits::FromEnvironment().publications;
  std::vector<std::future<void>> publications;
  std::exception_ptr publication_error;
  const auto collect = [&](std::future<void> &task) {
    try {
      task.get();
    } catch (...) {
      if (!publication_error)
        publication_error = std::current_exception();
    }
  };
  std::string name;
  while (std::getline(names, name)) {
    if (name.empty())
      continue;
    const auto raw = command_support_.RunCommandCapture(
        docker + " inspect --format " +
        command_support_.ShellQuote(
            "{\"labels\":{{json .Config.Labels}},\"state\":{{json .State}}}") +
        " " + command_support_.ShellQuote(name));
    const auto container = nlohmann::json::parse(raw, nullptr, false);
    if (!container.is_object())
      continue;
    const auto labels = container.at("labels");
    const int assignment_id =
        std::stoi(labels.at("naim.training.assignment").get<std::string>());

    std::unique_lock progress_lock(progress_mutex);
    const std::filesystem::path output(
        labels.at("naim.training.output").get<std::string>());
    const auto cursor_path =
        output / ("supervisor-" + std::to_string(assignment_id) + ".json");
    nlohmann::json cursors = nlohmann::json::object();
    {
      std::ifstream file(cursor_path);
      if (file) {
        file >> cursors;
      }
    }
    const auto saved_cursors = cursors;
    std::ifstream job_file(
        output / ("training-job-" + std::to_string(assignment_id) + ".json"));
    nlohmann::json job;
    job_file >> job;
    ReportTrainingGpuLease(job, container.at("state"), node_name, *backend,
                           assignment_id);
    const bool running = container.at("state").value("Running", false);
    // Publication keeps its phase. This pass observes running work and settles
    // stopped GPU allocations, but never repeats checkpoint export or delivery.
    if (!finalize && !running)
      continue;
    bool delivered = true;
    bool rejected = false;
    for (const std::string stream : {"metrics", "logs", "events"}) {
      std::ifstream file(output / (stream + ".jsonl"), std::ios::binary);
      if (!file)
        continue;
      const auto offset = cursors.value(stream, std::uint64_t{0});
      file.seekg(static_cast<std::streamoff>(offset));
      std::string line;
      std::uint64_t position = offset;
      nlohmann::json batch = nlohmann::json::array();
      const auto flush = [&]() {
        if (!batch.empty() &&
            !backend->UpdateHostAssignmentProgress(
                assignment_id,
                nlohmann::json{{"phase", "running"},
                               {"batch", batch},
                               {"job_id", labels.at("naim.training.job")}})) {
          rejected = true;
          return false;
        }
        cursors[stream] = position;
        batch = nlohmann::json::array();
        return true;
      };
      HostdTrainingProgressSampler sampler;
      // Bound forwarded records, not raw file checks. Otherwise a completed
      // verification can wait hours behind repetitive progress events.
      int count = 0;
      while (count < 2000 && std::getline(file, line)) {
        if (file.eof()) break;
        auto event = nlohmann::json::parse(line, nullptr, false);
        if (event.is_object() && event.value("attempt", assignment_id) == assignment_id) {
          event["event_kind"] = stream == "metrics" ? "metric" : stream == "logs" ? "log" : "event";
          event["attempt"] = assignment_id;
          event["source_offset"] = position;
          if (sampler.ShouldForward(stream, event)) {
            batch.push_back(std::move(event));
            ++count;
          }
        }
        position = static_cast<std::uint64_t>(file.tellg());
        if (batch.size() >= 200 && !flush()) { delivered = false; break; }
      }
      if (delivered && !flush()) delivered = false;
      if (file.good() && file.peek() != std::char_traits<char>::eof()) delivered = false;
    }
    if (cursors != saved_cursors) {
      {
        std::ofstream file(cursor_path.string() + ".tmp");
        file << cursors.dump();
      }
      std::filesystem::rename(cursor_path.string() + ".tmp", cursor_path);
    }
    progress_lock.unlock();
    if (running) {
      backend->UpdateHostAssignmentProgress(
          assignment_id,
          nlohmann::json{
          {"phase", "running"},
          {"event_kind", "heartbeat"},
          {"ts", std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()},
          {"job_id", labels.at("naim.training.job")}});
      continue;
    }
    const auto credential_file =
        labels.value("naim.training.credentials", std::string{});
    if (!credential_file.empty()) {
      const std::filesystem::path path(credential_file);
      if (path.filename() == std::to_string(assignment_id) + ".json" &&
          path.parent_path().filename() == "training-credentials") {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
      }
    }
    // A confirmed outcome closes the assignment before this worker can
    // finalize it. Remove only the stopped container. Keep all files.
    if ((delivered || rejected) &&
        backend->IsTrainingAssignmentClosed(assignment_id)) {
      command_support_.RunCommandOk(
          docker + " rm " + command_support_.ShellQuote(name) + " >/dev/null");
      continue;
    }
    if (!delivered)
      continue;
    auto report = ReadTrainingReport(output / "training-report.json");
    const auto job_id = job.at("job_id").get<std::string>();
    const int exit_code = container.at("state").value("ExitCode", -1);
    // A recovered checkpoint already has an independent compute receipt.
    // Reconciliation can retry its publication without running recovery again.
    const auto retained = ReadTrainingReport(TrainingComputeReport(output, assignment_id));
    if (MatchesTrainingResult(retained, job_id, assignment_id) &&
        HasRecoveredTrainingCheckpoint(retained)) {
      report = retained;
    } else if (!MatchesTrainingResult(report, job_id, assignment_id) ||
               exit_code == 124 || exit_code == 137) {
      const auto now=std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
      report={{"job_id",job.at("job_id")},{"assignment_id",assignment_id},{"status","failed"},
        {"elapsed_seconds",std::max<std::int64_t>(0,now-job.value("hostd_started_unix",now))},
        {"gpu_count",job.value("training_config",nlohmann::json::object()).value("gpu_ids",nlohmann::json::array()).size()},
        {"error_message",exit_code==124||exit_code==137? "Training reached its hard time limit. Check "
                                  "the saved checkpoint before recovery."
                                :"Training exited without a valid report."}};
    }
    if (report.value("status", std::string{}) == "failed" &&
        !HasRecoveredTrainingCheckpoint(report)) {
      report["checkpoints"] = nlohmann::json::array();
      if (job.value("runner_profile", std::string{}) == "naim-executor" &&
          std::filesystem::is_regular_file(output / "checkpoint-catalog.json")) {
        try {
          const auto command = HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
              command_support_, job,
              output / ("training-job-" + std::to_string(assignment_id) + ".json"),
              HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(job), true);
          if (!command_support_.RunCommandOk(command + " >" +
                  command_support_.ShellQuote((output / "checkpoint-recovery.log").string()) + " 2>&1"))
            throw std::runtime_error("The completed native checkpoint could not be verified.");
          nlohmann::json recovered;
          std::ifstream input(output / "checkpoint-recovery.json");
          input >> recovered;
          const auto image = job.at("training_config").at("executor_manifest").at("image");
          if (recovered.value("job_id", std::string{}) != job.at("job_id").get<std::string>() ||
              recovered.value("assignment_id", -1) != assignment_id ||
              recovered.at("executor_image") != image || !HasRecoveredTrainingCheckpoint(recovered))
            throw std::runtime_error("The recovered checkpoint belongs to different work.");
          for (const auto &key : {"outputs", "materialized_replicas", "checkpoint_recovery"})
            if (recovered.contains(key)) report[key] = recovered.at(key);
          for (const auto &checkpoint : report.at("outputs"))
            report["checkpoints"].push_back({{"path", checkpoint.at("path")},
                {"resumable", true}, {"sha256", checkpoint.at("sha256")},
                {"format", checkpoint.at("format")}, {"step", checkpoint.at("step")}});
          const auto saved = TrainingComputeReport(output, assignment_id);
          std::filesystem::create_directories(saved.parent_path());
          SaveTrainingReport(saved, report);
        } catch (const std::exception &error) {
          report["checkpoint_recovery"] = {{"status", "failed"}, {"error", error.what()}};
          report["checkpoints"] = nlohmann::json::array();
          report.erase("outputs");
          report.erase("materialized_replicas");
        }
      }
    }
    if (auto session = backend->NewPublicationSession()) {
      while (publications.size() >= publication_limit) {
        auto ready = std::find_if(
            publications.begin(), publications.end(), [](auto &task) {
              return task.wait_for(std::chrono::milliseconds(0)) ==
                     std::future_status::ready;
            });
        if (ready != publications.end()) {
          collect(*ready);
          publications.erase(ready);
        } else
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      publications.push_back(std::async(
          std::launch::async,
          [this, job, node_name, session = std::move(session), assignment_id,
           report = std::move(report), exit_code, name]() mutable {
            FinalizeModelTrainingJob(job, node_name, session.get(),
                                     assignment_id, std::move(report),
                                     exit_code, name);
          }));
    } else {
      FinalizeModelTrainingJob(
          job, node_name, backend, assignment_id, std::move(report),
          exit_code, name);
    }
  }
  for (auto &task : publications)
    collect(task);
  if (publication_error)
    std::rethrow_exception(publication_error);
}

nlohmann::json
HostdAppAssignmentSupport::VerifyModelTrainingResult(nlohmann::json job,
                                                     bool recover) const {
  const std::filesystem::path output(job.at("output_root").get<std::string>());
  nlohmann::json original;
  {
    std::ifstream input(output /
                        ("training-job-" +
                         std::to_string(job.at("assignment_id").get<int>()) +
                         ".json"));
    input >> original;
  }
  for (const auto *key :
       {"job_id", "assignment_id", "output_root", "node_name"})
    if (original.at(key) != job.at(key))
      throw std::runtime_error(
          "The retained result belongs to different work.");
  original["_training_path_context"] = job.at("_training_path_context");
  const auto image =
      job.value("result_finalization_image", original.at("training_config")
                                                 .at("executor_manifest")
                                                 .at("image")
                                                 .get<std::string>());
  original["result_finalization_image"] = image;
  original["recover_exported_result"] = recover;
  const auto receipt_path =
      output / "reports" /
      ("assignment-" + std::to_string(job.at("assignment_id").get<int>()) +
       ".json");
  nlohmann::json retained;
  {
    std::ifstream input(receipt_path);
    if (input)
      input >> retained;
  }
  if (retained.is_object() &&
      retained.value("job_id", "") == job.at("job_id").get<std::string>() &&
      retained.value("assignment_id", -1) ==
          job.at("assignment_id").get<int>() &&
      (retained.value("status", "") == "completed" ||
       retained.value("status", "") == "stopped") &&
      retained.value("executor_image", "") == original.at("training_config")
                                                  .at("executor_manifest")
                                                  .at("image")
                                                  .get<std::string>() &&
      retained.value("result_finalization", nlohmann::json::object())
              .value("status", "") == "verified" &&
      retained.at("result_finalization").value("image", "") == image) {
    // This is the same retained compute receipt used by publication retries.
    // The storage receiver still checks every published payload against
    // SHA-256.
    return retained;
  }
  const auto path = output / "result-finalization-job.json";
  {
    std::ofstream file(path);
    file << original.dump();
    file.close();
    if (!file)
      throw std::runtime_error("Cannot save result verification inputs.");
  }
  const auto command =
      HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support_, original, path, image, false, true);
  if (!command_support_.RunCommandOk(
          command + " >" +
          command_support_.ShellQuote(
              (output / "result-finalization.log").string()) +
          " 2>&1"))
    throw std::runtime_error(
        "CPU result verification failed. Inspect result-finalization.log.");
  nlohmann::json report;
  {
    std::ifstream input(output / "training-report.json");
    input >> report;
  }
  if (report.at("job_id") != job.at("job_id") ||
      report.at("assignment_id") != job.at("assignment_id") ||
      report.value("result_finalization", nlohmann::json::object())
              .value("status", "") != "verified")
    throw std::runtime_error("The result verification receipt is invalid.");
  return report;
}

void HostdAppAssignmentSupport::FinalizeModelTrainingJob(
    const nlohmann::json& job, const std::string& node_name, HostdBackend* backend,
    int assignment_id, nlohmann::json report, int exit_code,
    const std::string& container_name) const {
  // Serialize one workspace, not all publications on this worker. Retained
  // file transfers use the bounded launcher pool while the supervisor can
  // finish unrelated model results.
  static std::mutex locks_mutex;
  static std::map<std::string, std::weak_ptr<std::mutex>> locks;
  std::shared_ptr<std::mutex> workspace_mutex;
  {
    const std::lock_guard guard(locks_mutex);
    std::erase_if(locks, [](const auto &entry) {
      return entry.second.expired();
    });
    auto &saved = locks[job.at("output_root").get<std::string>()];
    workspace_mutex = saved.lock();
    if (!workspace_mutex) {
      workspace_mutex = std::make_shared<std::mutex>();
      saved = workspace_mutex;
    }
  }
  const std::lock_guard publication_lock(*workspace_mutex);
  TrainingAssignmentActivity activity(assignment_id);
  const auto compute_receipt = naim::TrainingExportReceipt(
      report, job.at("job_id"), assignment_id, exit_code);
  if (!compute_receipt.is_null() &&
      !backend->UpdateHostAssignmentProgress(
          assignment_id, nlohmann::json{{"phase", "finalizing"},
                                        {"job_id", job.at("job_id")},
                                        {"report", compute_receipt}}))
    return;
  if (!backend->MayContinueTrainingPublication(assignment_id, true))
    return;
  const std::filesystem::path output(job.at("output_root").get<std::string>());
  const auto job_id = job.at("job_id").get<std::string>();
  const auto config = job.value("training_config", nlohmann::json::object());
  if (config.contains("gpu_lease_id")) {
    const auto receipt_path =
        output / "reports" /
        ("gpu-receipt-" + std::to_string(assignment_id) + ".json");
    if (std::filesystem::is_regular_file(receipt_path)) {
      nlohmann::json receipt;
      std::ifstream input(receipt_path);
      input >> receipt;
      backend->ExchangeTrainingBudget(node_name, receipt);
    } else {
      const auto name = HostdTrainingRuntimeCommandSupport::ContainerName(job);
      const auto state =
          nlohmann::json::parse(command_support_.RunCommandCapture(
                                    command_support_.ResolvedDockerCommand() +
                                    " inspect --format '{{json .State}}' " +
                                    command_support_.ShellQuote(name)),
                                nullptr, false);
      if (!state.is_object() || state.value("Running", true))
        throw std::runtime_error(
            "Confirm GPU container exit before result publication.");
      ReportTrainingGpuLease(job, state, node_name, *backend, assignment_id);
    }
  }
  if (exit_code == 0 && report.value("status", "") == "finalizing") {
    backend->UpdateHostAssignmentProgress(
        assignment_id,
        nlohmann::json{{"phase", "finalizing"},
                       {"event_kind", "event"},
                       {"job_id", job_id},
                       {"title", "Checking exported results on CPU"}});
    try {
      report = VerifyModelTrainingResult(job, false);
    } catch (const std::exception &error) {
      report["status"] = "failed";
      report["error_message"] = error.what();
      report.erase("outputs");
      report.erase("materialized_replicas");
    }
  }
  const bool valid_report = MatchesTrainingResult(report, job_id, assignment_id);
  const auto status =
      valid_report ? report.value("compute_status",
                                  report.value("status", std::string("failed")))
                   : "failed";
  const bool compute_success = valid_report &&
                               (status == "completed" || status == "stopped") &&
                               exit_code == 0;
  const bool checkpoint_only =
      valid_report && status == "failed" &&
      HasRecoveredTrainingCheckpoint(report) &&
      job.at("training_config")
              .value("storage_publication", nlohmann::json::object())
              .value("format", std::string{}) == "files-v2";
  bool success = compute_success || checkpoint_only;
  if (checkpoint_only)
    report["status"] = "failed";
  std::string error = valid_report
                          ? report.value("error_message", std::string{})
                          : "training container exited without a valid result";
  report["compute_status"] = status;
  if (status == "failed" && !report.contains("compute_error_message"))
    report["compute_error_message"] = error;
  bool publication_retry = false;
  bool publication_stopped = false;
  bool local_publication = false;
  static std::counting_semaphore<2> publication_slots(
      naim::storage::BatchLimits::FromEnvironment().publications);
  struct PublicationSlot {
    std::counting_semaphore<2> *slots = nullptr;
    ~PublicationSlot() {
      if (slots)
        slots->release();
    }
  } publication_slot;
  if (success && config.contains("storage_publication")) {
    while (!publication_slots.try_acquire_for(std::chrono::seconds(1)))
      if (!backend->MayContinueTrainingPublication(assignment_id, true))
        return;
    publication_slot.slots = &publication_slots;
    if (!backend->MayContinueTrainingPublication(assignment_id, true))
      return;
    const auto& publication = config.at("storage_publication");
    const auto archive = output / ("publication-" + std::to_string(assignment_id) + ".tar");
    const std::string target = publication.at("node_name").get<std::string>();
    std::string relative = publication.at("relative_root").get<std::string>() +
                           "/" + job_id + "/assignment-" +
                           std::to_string(assignment_id) + ".tar";
    const bool files = publication.value("format", std::string{}) == "files-v2";
    auto retained_compute = report;
    retained_compute["status"] = "publishing";
    retained_compute["storage_publication"] = {
        {"type", files ? "files-v2" : "tar"},
        {"node_name", target}, {"status", "publishing"}};
    if (!backend->UpdateHostAssignmentProgress(
            assignment_id, {{"phase", "publishing"}, {"event_kind", "event"},
                            {"job_id", job_id}, {"report", retained_compute}}))
      return;
    if (files) {
      try {
        auto next_control = std::chrono::steady_clock::time_point::min();
        const auto may_continue = [&] {
          if (publication_stopped)
            return false;
          const auto now = std::chrono::steady_clock::now();
          if (now < next_control)
            return true;
          publication_stopped =
              !backend->MayContinueTrainingPublication(assignment_id, true);
          next_control = now + std::chrono::seconds(1);
          return !publication_stopped;
        };
        std::set<std::string> existing;
        for (const auto &version :
             publication.value("existing_versions", nlohmann::json::array()))
          existing.insert("training/artifacts/v2/" +
                          version.get<std::string>() + "/payload/");
        std::size_t reused_files = 0;
        std::size_t files_done = 0;
        std::uintmax_t bytes_done = 0;
        auto next_progress = std::chrono::steady_clock::time_point::min();
        const auto publication_progress = [&](std::uintmax_t current_file,
                                              bool force = false) {
          if (!may_continue())
            throw std::runtime_error(
                "Storage publication was stopped. Local results are retained.");
          const auto now = std::chrono::steady_clock::now();
          if (!force && now < next_progress)
            return;
          next_progress = now + std::chrono::seconds(1);
          if (!backend->UpdateHostAssignmentProgress(
                  assignment_id,
                  nlohmann::json{{"phase", "publishing"},
                                 {"title", "Saving checked results"},
                                 {"event_kind", "metrics"},
                                 {"job_id", job_id},
                                 {"files_done", files_done},
                                 {"bytes_done", bytes_done + current_file},
                                 {"reused_payload_files", reused_files}})) {
            publication_stopped = true;
            throw std::runtime_error(
                "The assignment no longer accepts publication progress.");
          }
        };
        const auto publish = [&](const std::filesystem::path &source,
                                 const std::string &destination,
                                 const std::string &sha, std::uintmax_t size) {
          if (!may_continue())
            throw std::runtime_error(
                "Storage publication was stopped. Local results are retained.");
          const auto payload_marker = destination.find("/payload/");
          if (payload_marker != std::string::npos &&
              existing.contains(destination.substr(0, payload_marker + 9))) {
            ++reused_files;
            ++files_done;
            bytes_done += size;
            publication_progress(0);
            return;
          }
          if (target == node_name) {
            PublishTrainingFileLocally(
                job, source, destination, sha, size,
                [&](std::uintmax_t done) { publication_progress(done); });
          } else {
            StorageUploadOptions options;
            options.expected_sha256 = sha;
            options.may_continue = may_continue;
            std::string failure;
            if (!bootstrap_model_support_.UploadStorageArtifact(
                    source.string(), target, destination, node_name, backend,
                    assignment_id, options, &failure))
              throw std::runtime_error(
                  failure.empty() ? "The storage file upload did not complete."
                                  : failure);
          }
          ++files_done;
          bytes_done += size;
          publication_progress(0);
        };
        nlohmann::json batch_stats = nlohmann::json::object();
        TrainingBatchPublisher batch;
        if (target != node_name) {
          batch = [&](const std::vector<naim::storage::BatchFile> &files) {
            std::vector<naim::storage::BatchFile> pending;
            for (const auto &file : files) {
              const auto marker = file.relative_path.find("/payload/");
              if (marker != std::string::npos &&
                  existing.contains(file.relative_path.substr(0, marker + 9))) {
                ++reused_files;
                ++files_done;
                bytes_done += file.size_bytes;
              } else
                pending.push_back(file);
            }
            if (!pending.empty())
              bootstrap_model_support_.UploadStorageArtifactFiles(
                  pending, target, node_name, backend, assignment_id,
                  output / "transfer-batches", may_continue,
                  [&](const nlohmann::json &value) {
                    auto progress = value;
                    progress["files_done"] =
                        files_done + value.at("files_done").get<std::size_t>();
                    progress["files_total"] = files_done + pending.size();
                    progress["bytes_done"] =
                        bytes_done +
                        value.at("bytes_done").get<std::uintmax_t>();
                    progress["bytes_total"] =
                        bytes_done +
                        value.at("bytes_total").get<std::uintmax_t>();
                    progress["reused_payload_files"] =
                        reused_files +
                        value.at("reused_payload_files").get<std::size_t>();
                    progress["event_kind"] = "metrics";
                    progress["job_id"] = job_id;
                    progress["ts"] =
                        std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
                    batch_stats = progress;
                    if (!backend->UpdateHostAssignmentProgress(assignment_id,
                                                               progress))
                      throw std::runtime_error("The assignment no longer "
                                               "accepts publication progress.");
                  });
          };
        }
        PublishTrainingArtifactFiles(job, target, report, publish, {}, batch);
        report["storage_publication"]["reused_payload_files"] = reused_files;
        for (const auto *key :
             {"files_done", "files_total", "bytes_done", "bytes_total",
              "reused_payload_files", "reused_bytes", "transferred_bytes",
              "transfer_bytes_per_second", "publication_elapsed_seconds",
              "completed_batches"})
          if (batch_stats.contains(key))
            report["storage_publication"][key] = batch_stats.at(key);
        // Save report-only operations too. The report does not hash itself.
        const auto snapshot_bytes = report.dump(2) + "\n";
        const auto report_sha = naim::ComputeSha256Hex(snapshot_bytes);
        const auto snapshot = output / "reports" /
                              ("publication-" + std::to_string(assignment_id) +
                               "-" + report_sha + ".json");
        std::filesystem::create_directories(snapshot.parent_path());
        if (!std::filesystem::exists(snapshot)) {
          std::ofstream saved(snapshot);
          saved << snapshot_bytes;
          saved.close();
          if (!saved)
            throw std::runtime_error(
                "The publication report could not be saved.");
        }
        const auto report_relative =
            publication.at("relative_root").get<std::string>() + "/" + job_id +
            "/assignment-" + std::to_string(assignment_id) + "/reports/" +
            report_sha + ".json";
        publish(snapshot, report_relative, report_sha,
                std::filesystem::file_size(snapshot));
        report["storage_publication"]["report_relative_path"] = report_relative;
        report["storage_publication"]["report_sha256"] = report_sha;
        publication_progress(0, true);
        local_publication = target == node_name;
      } catch (const std::exception &failure) {
        success = false;
        error = failure.what();
        report["storage_publication"] = {
            {"type", "files-v2"}, {"node_name", target}, {"status", "failed"}};
      }
    } else {
      if (!std::filesystem::exists(archive)) {
        const auto partial = archive.string() + ".partial";
        const auto command =
            "tar --exclude='publication-*.tar' --exclude='*.partial' -cf " +
            command_support_.ShellQuote(partial) + " -C " +
            command_support_.ShellQuote(output.string()) + " .";
        success = command_support_.RunCommandOk(command);
        if (success)
          std::filesystem::rename(partial, archive);
        if (!success)
          error = "training output archive could not be created";
      }
      if (success && target == node_name) {
        // The output archive is already on canonical storage. Keep that exact
        // file; self-publication must not require a LAN link to the same node.
        relative = TrainingPaths(job.at("_training_path_context"))
                       .StorageRelative(archive)
                       .generic_string();
        local_publication = true;
      } else if (success) {
        success = bootstrap_model_support_.UploadStorageArtifact(
            archive.string(), target, relative, node_name, backend,
            assignment_id, StorageUploadOptions{}, &error);
      }
      report["storage_publication"] = {
          {"node_name", target},
          {"relative_path", relative},
          {"status", success ? "verified" : "failed"}};
      if (success) {
        report["storage_publication"]["archive_sha256"] =
            naim::ComputeFileSha256Hex(archive.string());
        report["storage_publication"]["size_bytes"] =
            std::filesystem::file_size(archive);
      }
    }
    if (!success) {
      if (error.empty()) error = "storage publication failed";
      error = "training output is saved locally; " + error;
      report["storage_publication"]["error"] = error;
      report["status"] = "failed";
      report["error_message"] = error;
      publication_retry =
          !publication_stopped &&
          (files || std::filesystem::is_regular_file(archive)) &&
          job.value("publication_attempt", 1) <
              job.value("publication_max_attempts", 3);
      report["storage_publication"]["retry_pending"] = publication_retry;
      if (publication_retry) {
        report["status"] = "publishing";
        report["error_message"] = "";
      } else if (publication_stopped) {
        report["status"] = compute_success ? "stopped" : "failed";
        report["stop_reason"] = "operator_stop";
        report["storage_publication"]["status"] = "stopped";
      }
    }
  }
  if (success)
    report["status"] = status;
  SaveTrainingReport(output / "training-report.json", report);
  if (!backend->UpdateHostAssignmentProgress(
          assignment_id,
          nlohmann::json{
              {"phase", success               ? status
                        : publication_stopped ? "stopped"
                        : publication_retry   ? "publishing"
                                              : "failed"},
              {"event_kind", "event"},
              {"report", report},
              {"job_id", job_id},
              {"error_message", (success && compute_success) || publication_retry ? "" : error}}))
    return;
  if (!backend->TransitionClaimedHostAssignment(assignment_id,
          success && compute_success ? naim::HostAssignmentStatus::Applied :
              publication_retry ? naim::HostAssignmentStatus::Pending : naim::HostAssignmentStatus::Failed,
          success && compute_success ? "training " + status : error)) return;
  if (!container_name.empty())
    command_support_.RunCommandOk(
        command_support_.ResolvedDockerCommand() + " rm " +
        command_support_.ShellQuote(container_name) + " >/dev/null");
  if (success && config.contains("storage_publication") && !local_publication) {
    std::error_code ignored;
    std::filesystem::remove(output / ("publication-" + std::to_string(assignment_id) + ".tar"), ignored);
  }
}

void HostdAppAssignmentSupport::ReadModelArtifactChunk(
    const nlohmann::json& payload,
    const std::string& node_name,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (backend == nullptr || !assignment_id.has_value()) {
    throw std::runtime_error("model-artifact-read-chunk requires a controller assignment");
  }
  const std::string source_node_name = payload.value("source_node_name", node_name);
  if (source_node_name != node_name) {
    throw std::runtime_error("model-artifact-read-chunk source node mismatch");
  }
  const std::string source_path =
      model_artifact_request_support_.NormalizePathString(
          std::filesystem::path(payload.value("source_path", std::string{})));
  if (source_path.empty() || source_path.front() != '/') {
    throw std::runtime_error("model-artifact-read-chunk payload is missing source_path");
  }
  const std::uintmax_t offset =
      payload.contains("offset") && payload.at("offset").is_number_unsigned()
          ? payload.at("offset").get<std::uintmax_t>()
          : std::uintmax_t{0};
  std::uintmax_t max_bytes =
      payload.contains("max_bytes") && payload.at("max_bytes").is_number_unsigned()
          ? payload.at("max_bytes").get<std::uintmax_t>()
          : HostdModelArtifactRequestSupport::kMaxChunkBytes;
  if (max_bytes == 0 || max_bytes > HostdModelArtifactRequestSupport::kMaxChunkBytes) {
    max_bytes = HostdModelArtifactRequestSupport::kMaxChunkBytes;
  }

  std::ifstream input(source_path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open model artifact chunk source: " + source_path);
  }
  input.seekg(0, std::ios::end);
  const auto end_position = input.tellg();
  if (end_position < 0) {
    throw std::runtime_error("failed to determine model artifact size: " + source_path);
  }
  const std::uintmax_t total_size = static_cast<std::uintmax_t>(end_position);
  const bool offset_past_eof = offset >= total_size;
  std::uintmax_t bytes_to_read = 0;
  if (!offset_past_eof) {
    bytes_to_read = std::min(max_bytes, total_size - offset);
  }
  std::vector<unsigned char> bytes(static_cast<std::size_t>(bytes_to_read));
  if (bytes_to_read > 0) {
    input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    input.read(
        reinterpret_cast<char*>(bytes.data()),
        static_cast<std::streamsize>(bytes.size()));
    const auto bytes_read = input.gcount();
    if (bytes_read < 0) {
      throw std::runtime_error("failed to read model artifact chunk: " + source_path);
    }
    bytes.resize(static_cast<std::size_t>(bytes_read));
  }
  const std::uintmax_t next_offset = offset + bytes.size();
  backend->UpdateHostAssignmentProgress(
      *assignment_id,
      nlohmann::json{
          {"phase", "chunk-ready"},
          {"title", "Model artifact chunk ready"},
          {"detail", "Storage node read a model artifact chunk."},
          {"percent", next_offset >= total_size ? 100 : 50},
          {"transfer_id", payload.value("transfer_id", std::string{})},
          {"requester_node_name", payload.value("requester_node_name", std::string{})},
          {"source_node_name", source_node_name},
          {"source_path", source_path},
          {"offset", offset},
          {"next_offset", next_offset},
          {"bytes_read", bytes.size()},
          {"bytes_total", total_size},
          {"eof", next_offset >= total_size},
          {"bytes_base64", naim::EncodeBytesBase64(bytes)}});
}

void HostdAppAssignmentSupport::BuildModelArtifactManifest(
    const nlohmann::json& payload,
    const std::string& node_name,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (backend == nullptr || !assignment_id.has_value()) {
    throw std::runtime_error("model-artifact-build-manifest requires a controller assignment");
  }
  const std::string source_node_name = payload.value("source_node_name", node_name);
  if (source_node_name != node_name) {
    throw std::runtime_error("model-artifact-build-manifest source node mismatch");
  }
  if (!payload.contains("source_paths") || !payload.at("source_paths").is_array()) {
    throw std::runtime_error("model-artifact-build-manifest payload is missing source_paths");
  }

  nlohmann::json roots = nlohmann::json::array();
  nlohmann::json files = nlohmann::json::array();
  std::uintmax_t total_size = 0;
  int root_index = 0;
  for (const auto& source_path_item : payload.at("source_paths")) {
    if (!source_path_item.is_string()) {
      continue;
    }
    const std::filesystem::path source_path(
        model_artifact_request_support_.NormalizePathString(
            std::filesystem::path(source_path_item.get<std::string>())));
    const std::string source_path_text = source_path.string();
    if (source_path_text.empty() || source_path_text.front() != '/') {
      throw std::runtime_error("model-artifact-build-manifest source path must be absolute");
    }

    std::error_code error;
    if (!std::filesystem::exists(source_path, error) || error) {
      throw std::runtime_error("model artifact manifest source does not exist: " + source_path_text);
    }

    const bool source_is_directory = std::filesystem::is_directory(source_path, error) && !error;
    roots.push_back(
        nlohmann::json{
            {"source_path", source_path_text},
            {"kind", source_is_directory ? "directory" : "file"},
            {"root_index", root_index},
        });

    auto append_file =
        [&](const std::filesystem::path& current_path, const std::filesystem::path& relative_path) {
          if (!model_artifact_request_support_.IsSafeRelativePath(relative_path)) {
            throw std::runtime_error(
                "model artifact manifest contains unsafe relative path: " +
                relative_path.generic_string());
          }
          std::error_code file_error;
          const auto size = std::filesystem::file_size(current_path, file_error);
          if (file_error) {
            throw std::runtime_error(
                "failed to read model artifact file size: " + current_path.string());
          }
          total_size += size;
          const std::string sha256 = naim::ComputeFileSha256Hex(current_path.string());
          files.push_back(
              nlohmann::json{
                  {"root_index", root_index},
                  {"source_path", model_artifact_request_support_.NormalizePathString(current_path)},
                  {"relative_path", relative_path.generic_string()},
                  {"size_bytes", size},
                  {"sha256", sha256},
              });
        };

    if (source_is_directory) {
      for (std::filesystem::recursive_directory_iterator iterator(
               source_path,
               std::filesystem::directory_options::skip_permission_denied,
               error);
           !error && iterator != std::filesystem::recursive_directory_iterator();
           iterator.increment(error)) {
        if (error) {
          break;
        }
        if (!iterator->is_regular_file(error)) {
          error.clear();
          continue;
        }
        error.clear();
        append_file(iterator->path(), iterator->path().lexically_relative(source_path));
      }
      if (error) {
        throw std::runtime_error(
            "failed to walk model artifact directory: " + source_path_text);
      }
    } else if (std::filesystem::is_regular_file(source_path, error) && !error) {
      append_file(source_path, source_path.filename());
    } else {
      throw std::runtime_error(
          "model artifact manifest source is neither file nor directory: " + source_path_text);
    }
    ++root_index;
  }

  if (files.empty()) {
    throw std::runtime_error("model artifact manifest has no files");
  }
  const std::string manifest_sha256 = naim::ComputeSha256Hex(
      model_artifact_request_support_.BuildManifestCanonicalText(files));

  backend->UpdateHostAssignmentProgress(
      *assignment_id,
      nlohmann::json{
          {"phase", "manifest-ready"},
          {"title", "Model artifact manifest ready"},
          {"detail", "Storage node built a model artifact file manifest."},
          {"percent", 100},
          {"transfer_id", payload.value("transfer_id", std::string{})},
          {"requester_node_name", payload.value("requester_node_name", std::string{})},
          {"source_node_name", source_node_name},
          {"roots", roots},
          {"files", files},
          {"file_count", files.size()},
          {"bytes_total", total_size},
          {"manifest_algorithm", "naim-model-manifest-v1"},
          {"manifest_sha256", manifest_sha256},
      });
}

void HostdAppAssignmentSupport::ApplyKnowledgeVaultService(
    const nlohmann::json& payload,
    const std::string& node_name,
    const std::string& storage_root,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (backend == nullptr || !assignment_id.has_value()) {
    throw std::runtime_error("knowledge-vault-apply requires a controller assignment");
  }
  const std::string service_id = payload.value("service_id", std::string("kv_default"));
  const bool read_only = payload.value("read_only", false);
  if (read_only && service_id == "kv_default") {
    throw std::runtime_error("the default knowledge vault cannot be read-only");
  }
  const std::string image = payload.value("image", std::string{});
  const std::string endpoint_host =
      payload.value("endpoint_host", std::string("127.0.0.1"));
  const auto additional_endpoint_hosts = payload.value(
      "additional_endpoint_hosts", std::vector<std::string>{});
  const int port = payload.value("endpoint_port", 18200);
  if (image.empty()) {
    throw std::runtime_error("knowledge-vault-apply payload is missing image");
  }
  if (port <= 0) {
    throw std::runtime_error("knowledge-vault-apply endpoint port is invalid");
  }
  if (endpoint_host.empty()) {
    throw std::runtime_error("knowledge-vault-apply endpoint host is empty");
  }
  if (read_only &&
      (endpoint_host != "127.0.0.1" || !additional_endpoint_hosts.empty())) {
    throw std::runtime_error("read-only knowledge archives must use local loopback");
  }

  const std::string container_name =
      container_name_support_.KnowledgeVaultContainerName(service_id);
  const std::string effective_storage_root =
      storage_root.empty() ? payload.value("storage_root", std::string{}) : storage_root;
  if (effective_storage_root.empty()) {
    throw std::runtime_error("knowledge-vault-apply storage root is empty");
  }
  const std::filesystem::path service_root =
      std::filesystem::path(effective_storage_root) / "knowledge-vault" /
      container_name_support_.KnowledgeVaultStorageSegment(service_id);
  if (read_only) {
    if (!std::filesystem::is_directory(knowledge_vault_command_support_.StorePath(service_root))) {
      throw std::runtime_error("read-only knowledge archive store is missing");
    }
  } else {
    std::filesystem::create_directories(service_root);
  }

  backend->UpdateHostAssignmentProgress(
      *assignment_id,
      nlohmann::json{
          {"phase", "starting"},
          {"title", "Starting knowledge vault"},
          {"detail", "Hostd is preparing the knowledge vault container."},
          {"percent", 10},
          {"service_id", service_id},
          {"node_name", node_name},
          {"storage_root", service_root.string()}});

  const std::string docker = command_support_.ResolvedDockerCommand();
  const naim::security::OperatorServiceTokenReader token_reader;
  (void)token_reader.Knowledge(settings_.knowledge_token_file);
  const auto container_logging = naim::ResolveContainerLoggingConfig(settings_.compose.logging, {});
  const std::string run_command =
      knowledge_vault_command_support_.BuildRunCommand(
          command_support_, docker, container_name, endpoint_host, port,
          service_root.string(), service_id, node_name,
          settings_.knowledge_token_file, image,
          payload.value("rocksdb_max_open_files", std::string("256")),
          container_logging.driver, container_logging.max_size,
          container_logging.max_file, container_logging.compress,
          payload.value("malloc_arena_max", std::string("4")),
          payload.value("malloc_trim_threshold_bytes", std::string("131072")),
          read_only, additional_endpoint_hosts);
  if (!command_support_.EnsureDockerImage(docker, image)) {
    throw std::runtime_error("failed to pull knowledge vault image: " + image);
  }
  command_support_.RunCommandOk(docker + " rm -f " +
                                command_support_.ShellQuote(container_name) +
                                " >/dev/null 2>&1 || true");
  if (!command_support_.RunCommandOk(run_command)) {
    throw std::runtime_error("failed to start knowledge vault container: " + container_name);
  }

  HostdRuntimeHttpResponse health;
  bool ready = false;
  constexpr int kHealthProbeIntervalMilliseconds = 250;
  constexpr int kDefaultHealthTimeoutSeconds = 120;
  constexpr int kMinimumHealthTimeoutSeconds = 10;
  constexpr int kMaximumHealthTimeoutSeconds = 600;
  constexpr int kProgressIntervalSeconds = 10;
  const int health_timeout_seconds = std::clamp(
      payload.value("health_timeout_seconds", kDefaultHealthTimeoutSeconds),
      kMinimumHealthTimeoutSeconds,
      kMaximumHealthTimeoutSeconds);
  const int health_probe_attempts =
      health_timeout_seconds * 1000 / kHealthProbeIntervalMilliseconds;
  const int progress_interval_attempts =
      kProgressIntervalSeconds * 1000 / kHealthProbeIntervalMilliseconds;
  for (int attempt = 0; attempt < health_probe_attempts; ++attempt) {
    try {
      health = runtime_http_proxy_.Send(
          "127.0.0.1",
          port,
          "GET",
          "/health",
          "",
          {},
          HostdRuntimeProxyPolicy::Runtime);
      if (health.status_code >= 200 && health.status_code < 300) {
        ready = true;
        break;
      }
    } catch (const std::exception&) {
    }
    if ((attempt + 1) % progress_interval_attempts == 0) {
      const int elapsed_seconds =
          (attempt + 1) * kHealthProbeIntervalMilliseconds / 1000;
      backend->UpdateHostAssignmentProgress(
          *assignment_id,
          nlohmann::json{
              {"phase", "starting"},
              {"title", "Waiting for knowledge vault"},
              {"detail",
               "Knowledge vault is opening its persistent index (" +
                   std::to_string(elapsed_seconds) + "s elapsed)."},
              {"percent", std::min(90, 10 + elapsed_seconds * 80 /
                                                  health_timeout_seconds)},
              {"service_id", service_id},
              {"node_name", node_name},
              {"health_timeout_seconds", health_timeout_seconds}});
    }
    std::this_thread::sleep_for(
        std::chrono::milliseconds(kHealthProbeIntervalMilliseconds));
  }
  if (!ready) {
    throw std::runtime_error(
        "knowledge vault container did not become healthy within " +
        std::to_string(health_timeout_seconds) + " seconds");
  }

  backend->UpdateHostAssignmentProgress(
      *assignment_id,
      nlohmann::json{
          {"phase", "completed"},
          {"title", "Knowledge vault ready"},
          {"detail", "Knowledge vault container is running on this storage node."},
          {"percent", 100},
          {"service_id", service_id},
          {"node_name", node_name},
          {"container_name", container_name},
          {"endpoint_port", port},
          {"health_status_code", health.status_code}});
}

void HostdAppAssignmentSupport::StopKnowledgeVaultService(
    const nlohmann::json& payload,
    const std::string& node_name,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (backend == nullptr || !assignment_id.has_value()) {
    throw std::runtime_error("knowledge-vault-stop requires a controller assignment");
  }
  const std::string service_id = payload.value("service_id", std::string("kv_default"));
  const std::string container_name =
      container_name_support_.KnowledgeVaultContainerName(service_id);
  const std::string docker = command_support_.ResolvedDockerCommand();
  const std::string command = docker + " rm -f " +
                              command_support_.ShellQuote(container_name) +
                              " >/dev/null 2>&1 || true";
  if (!command_support_.RunCommandOk(command)) {
    throw std::runtime_error("failed to stop knowledge vault container: " + container_name);
  }
  backend->UpdateHostAssignmentProgress(
      *assignment_id,
      nlohmann::json{
          {"phase", "completed"},
          {"title", "Knowledge vault stopped"},
          {"detail", "Hostd stopped the knowledge vault container."},
          {"percent", 100},
          {"service_id", service_id},
          {"node_name", node_name},
          {"container_name", container_name}});
}

void HostdAppAssignmentSupport::InspectKnowledgeVaultService(
    const nlohmann::json& payload,
    const std::string& node_name,
    const std::string& storage_root,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (backend == nullptr || !assignment_id.has_value()) {
    throw std::runtime_error("knowledge-vault-inspect requires a controller assignment");
  }
  const std::string service_id = payload.value("service_id", std::string("kv_default"));
  const std::string image = payload.value("image", std::string{});
  const std::filesystem::path service_root =
      std::filesystem::path(storage_root) / "knowledge-vault" /
      container_name_support_.KnowledgeVaultStorageSegment(service_id);
  nlohmann::json candidate{
      {"service_id", service_id},
      {"node_name", node_name},
      {"status", "absent"},
  };
  const auto store_path = knowledge_vault_command_support_.StorePath(service_root);
  if (std::filesystem::exists(store_path / "CURRENT")) {
    std::string checkpoint_arguments;
    std::string status_path = "/v1/status";
    const auto checkpoints = payload.value("checkpoint_sequences", nlohmann::json::array());
    if (checkpoints.is_array() && checkpoints.size() == 1 && checkpoints.front().is_number_integer()) {
      checkpoint_arguments = " --checkpoint-sequence " +
          std::to_string(checkpoints.front().get<int>());
      status_path += "?checkpoint_sequence=" +
          std::to_string(checkpoints.front().get<int>());
    }
    bool inspected_live = false;
    try {
      const auto response = runtime_http_proxy_.Send(
          "127.0.0.1", payload.value("endpoint_port", 18200), "GET", status_path, "", {},
          HostdRuntimeProxyPolicy::KnowledgeVault);
      const auto parsed = nlohmann::json::parse(response.body, nullptr, false);
      if (response.status_code >= 200 && response.status_code < 300 && parsed.is_object()) {
        candidate = parsed;
        inspected_live = true;
      }
    } catch (const std::exception&) {
    }
    if (!inspected_live) {
      if (image.empty()) {
        throw std::runtime_error("knowledge-vault-inspect payload is missing image");
      }
      const std::string docker = command_support_.ResolvedDockerCommand();
      const std::string command =
          docker + " run --rm --network none -e NAIM_KNOWLEDGE_SERVICE_ID=" +
          command_support_.ShellQuote(service_id) +
          " -e NAIM_KNOWLEDGE_STORE_PATH=/naim/knowledge/store -v " +
          command_support_.ShellQuote(store_path.string() + ":/naim/knowledge/store") + " " +
          command_support_.ShellQuote(image) + " inspect" + checkpoint_arguments;
      const auto output = command_support_.Trim(command_support_.RunCommandCapture(command));
      const auto parsed = nlohmann::json::parse(output, nullptr, false);
      if (!parsed.is_object()) {
        throw std::runtime_error("knowledge vault inspection returned invalid JSON");
      }
      candidate = parsed;
    }
    candidate["node_name"] = node_name;
    if (!checkpoints.empty()) {
      auto hashes = nlohmann::json::object();
      hashes[std::to_string(candidate.value("checkpoint_sequence", 0))] =
          candidate.value("checkpoint_event_hash", std::string{});
      candidate["checkpoint_hashes"] = std::move(hashes);
    }
  }
  backend->UpdateHostAssignmentProgress(
      *assignment_id,
      nlohmann::json{{"phase", "completed"}, {"percent", 100}, {"candidate", candidate}});
}

void HostdAppAssignmentSupport::ExecuteRuntimeHttpProxy(
    const nlohmann::json& payload,
    const std::string& node_name,
    const std::string& state_root,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (backend == nullptr || !assignment_id.has_value()) {
    throw std::runtime_error("runtime-http-proxy requires a controller assignment");
  }

  const std::string host = payload.value("target_host", std::string{});
  const int port = payload.value("target_port", 0);
  const std::string method = payload.value("method", std::string{});
  const std::string path = payload.value("path", std::string{});
  std::string body = payload.value("body", std::string{});
  if (payload.contains("body_base64") && payload.at("body_base64").is_string()) {
    const auto encoded_body = payload.at("body_base64").get<std::string>();
    if (!encoded_body.empty()) {
      const auto bytes = naim::DecodeBytesBase64(encoded_body);
      body.assign(bytes.begin(), bytes.end());
    }
  }
  const std::string policy_name = payload.value("policy", std::string("runtime"));
  HostdRuntimeProxyPolicy policy = HostdRuntimeProxyPolicy::Runtime;
  if (policy_name == "knowledge-vault") {
    policy = HostdRuntimeProxyPolicy::KnowledgeVault;
  } else if (policy_name == "skills") {
    policy = HostdRuntimeProxyPolicy::Skills;
  } else if (policy_name == "webgateway") {
    policy = HostdRuntimeProxyPolicy::WebGateway;
  } else if (policy_name == "voice-listener") {
    policy = HostdRuntimeProxyPolicy::Voice;
  } else if (policy_name == "voice-maker") {
    policy = HostdRuntimeProxyPolicy::VoiceMaker;
  } else if (policy_name == "app") {
    policy = HostdRuntimeProxyPolicy::App;
  } else if (policy_name == "skill-runner") {
    policy = HostdRuntimeProxyPolicy::SkillRunner;
  } else if (policy_name == "office") {
    policy = HostdRuntimeProxyPolicy::Office;
  }
  auto headers = runtime_http_proxy_.ParseProxyHeaders(
      payload.value("headers", nlohmann::json::array()));
  if (policy == HostdRuntimeProxyPolicy::SkillRunner ||
      policy == HostdRuntimeProxyPolicy::Office) {
    // The controller names the plane; an empty name must not select another
    // plane of this node.
    const auto plane_name = payload.value("plane_name", std::string{});
    headers = HostdRuntimeHttpProxy::WithPlaneRuntimeToken(
        std::move(headers),
        plane_name.empty() ? std::nullopt
                           : local_state_repository_.LoadLocalAppliedState(
                                 state_root, node_name, plane_name),
        policy == HostdRuntimeProxyPolicy::Office ? naim::InstanceRole::Office
                                                  : naim::InstanceRole::SkillRunner);
  }

  backend->UpdateHostAssignmentProgress(
      *assignment_id,
      nlohmann::json{
          {"phase", "proxying"},
          {"title", "Proxying runtime HTTP"},
          {"detail", "Hostd is forwarding a controller request to a node-local runtime."},
          {"percent", 50},
          {"node_name", node_name},
          {"request_id", payload.value("request_id", std::string{})},
          {"target_host", host},
          {"target_port", port},
          {"method", method},
          {"path", path},
          {"policy", policy_name}});

  // Forward bounded batches while the runtime is still producing its response.
  // Sequence gaps are detected by the controller; partial results are never
  // accepted.
  const bool streaming = payload.value("stream", false);
  if (streaming && (policy != HostdRuntimeProxyPolicy::Runtime ||
                    method != "POST" || path != "/v1/chat/completions"))
    throw std::runtime_error("streaming is limited to runtime completions");
  nlohmann::json chunks = nlohmann::json::array();
  std::uint64_t sequence = 0;
  auto published = std::chrono::steady_clock::time_point{};
  const auto publish_stream = [&](bool complete) {
    if (!backend->UpdateHostAssignmentProgress(
        *assignment_id,
        nlohmann::json{{"phase", complete ? "completed" : "streaming"},
                       {"stream",
                        {{"version", 1},
                         {"chunks", chunks},
                         {"last_sequence", sequence},
                         {"complete", complete}}}}))
      throw std::runtime_error("runtime stream assignment is no longer active");
    published = std::chrono::steady_clock::now();
  };
  std::function<void(std::string_view)> receive;
  if (streaming)
    receive = [&](std::string_view bytes) {
      chunks.push_back(
          {{"seq", ++sequence},
           {"bytes", naim::EncodeBytesBase64(std::vector<unsigned char>(
                         bytes.begin(), bytes.end()))}});
      if (chunks.size() > 128) chunks.erase(chunks.begin());
      if (sequence == 1 || std::chrono::steady_clock::now() - published >=
                               std::chrono::milliseconds(100))
        publish_stream(false);
    };
  const HostdRuntimeHttpResponse response = runtime_http_proxy_.Send(
      host, port, method, path, body, headers, policy, receive,
      // This payload comes from the authenticated controller assignment, not
      // caller headers. The controller resolves the plane before queueing it.
      payload.value("plane_name", std::string{}));
  if (streaming) {
    publish_stream(true);
    return;
  }
  nlohmann::json response_headers = nlohmann::json::object();
  for (const auto& [key, value] : response.headers) {
    response_headers[key] = value;
  }
  backend->UpdateHostAssignmentProgress(
      *assignment_id,
      nlohmann::json{
          {"phase", "completed"},
          {"title", "Runtime HTTP proxied"},
          {"detail", "Hostd received the runtime HTTP response."},
          {"percent", 100},
          {"node_name", node_name},
          {"request_id", payload.value("request_id", std::string{})},
          {"response",
           nlohmann::json{
               {"status_code", response.status_code},
               {"content_type", response.content_type},
               {"body", response.body},
               {"headers", response_headers}}}});
}

void HostdAppAssignmentSupport::ExecuteHostSelfUpdate(
    const nlohmann::json& payload,
    const std::string& node_name,
    const std::optional<std::string>& host_private_key_path,
    const std::optional<std::string>& hostd_compose_file,
    const std::string& /*state_root*/,
    HostdBackend* backend,
    const std::optional<int>& assignment_id) const {
  if (backend == nullptr || !assignment_id.has_value()) {
    throw std::runtime_error("hostd-self-update requires a controller assignment");
  }
  if (!host_private_key_path.has_value() || host_private_key_path->empty()) {
    throw std::runtime_error("hostd-self-update requires --host-private-key");
  }

  const std::string release_tag = payload.value("release_tag", std::string{});
  const std::string image = payload.value("cli_image", std::string{});
  if (release_tag.empty() || image.empty()) {
    throw std::runtime_error(
        "hostd-self-update: the payload must contain release_tag and cli_image");
  }

  const std::filesystem::path hostd_root =
      install_layout_support_.ResolveHostdRootFromPrivateKeyPath(*host_private_key_path);
  if (hostd_root.empty()) {
    throw std::runtime_error("failed to derive hostd root from host private key path");
  }
  const std::filesystem::path compose_file =
      ResolveHostdSelfUpdateComposeFile(hostd_compose_file, hostd_root);
  const auto registry_config_dir = hostd_root / "install-state" / "registry-docker";
  const std::filesystem::path update_script =
      hostd_root / "install-state" / "hostd-self-update.sh";
  const std::filesystem::path update_log =
      hostd_root / "logs" / ("hostd-self-update-" + release_tag + ".log");
  const std::string docker_socket_group_id = command_support_.Trim(
      command_support_.RunCommandCapture("stat -c %g /var/run/docker.sock 2>/dev/null"));

  HostdSelfUpdateRequest request{
      release_tag, node_name, program_, image, hostd_root, compose_file, registry_config_dir,
      update_script, update_log, docker_socket_group_id,
      std::filesystem::exists(registry_config_dir / "config.json")};
  request.image = self_update_support_.PullUpdateImage(
      request, command_support_.ResolvedDockerCommand());
  const auto update_plan = self_update_support_.BuildPlan(request);

  file_support_.WriteTextFile(update_script.string(), update_plan.script_content);
  if (!command_support_.RunCommandOk(
          "chmod 0700 " + command_support_.ShellQuote(update_script.string()))) {
    throw std::runtime_error("failed to chmod hostd self-update script");
  }

  backend->UpdateHostAssignmentProgress(
      *assignment_id,
      nlohmann::json{
          {"phase", "scheduled"},
          {"title", "Hostd self-update scheduled"},
          {"detail", "Hostd queued its own container refresh via docker compose."},
          {"percent", 90},
          {"node_name", node_name},
          {"release_tag", release_tag},
          {"cli_image", image},
          {"resolved_image", request.image},
          {"compose_file_path", compose_file.string()},
          {"script_path", update_script.string()},
          {"log_path", update_log.string()},
          {"helper_container", update_plan.helper_container_name}});

  if (!command_support_.RunCommandOk(update_plan.launch_command)) {
    throw std::runtime_error("failed to launch hostd self-update helper container");
  }
}

void HostdAppAssignmentSupport::ShowStateOps(
    const std::string& db_path,
    const std::string& node_name,
    const std::string& artifacts_root,
    const std::string& storage_root,
    const std::optional<std::string>& runtime_root,
    const std::string& state_root) const {
  display_support_.ShowStateOps(
      db_path,
      node_name,
      artifacts_root,
      storage_root,
      runtime_root,
      state_root);
}

void HostdAppAssignmentSupport::AppendHostdEvent(
    HostdBackend& backend,
    const std::string& category,
    const std::string& event_type,
    const std::string& message,
    const nlohmann::json& payload,
    const std::string& plane_name,
    const std::string& node_name,
    const std::string& worker_name,
    const std::optional<int>& assignment_id,
    const std::optional<int>& rollout_action_id,
    const std::string& severity) const {
  observation_support_.AppendHostdEvent(
      backend,
      category,
      event_type,
      message,
      payload,
      plane_name,
      node_name,
      worker_name,
      assignment_id,
      rollout_action_id,
      severity);
}

}  // namespace naim::hostd

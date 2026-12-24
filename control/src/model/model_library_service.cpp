#include "naim/control/model/model_library_service.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/model/library_model.h"
#include "naim/control/model/model_library_metadata.h"
#include "naim/control/training/training_artifacts.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <process.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "naim/control/model/hugging_face_download.h"
#include "naim/control/model/model_deletion_job.h"
#include "naim/control/model/model_library_job_kind.h"
#include "naim/control/model/model_library_node_placement.h"
#include "naim/control/model/model_library_paths.h"
#include "naim/control/model/model_quantization.h"
#include "naim/control/model/model_usage.h"
#include "naim/control/model/saved_training_models.h"
#include "naim/core/platform_compat.h"
#include "naim/runtime/hugging_face_auth.h"
#include "naim/runtime/hugging_face_auth_header_file.h"
#include "naim/runtime/hugging_face_download.h"
#include "naim/runtime/model_download_staging.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr std::string_view kJobMetadataPrefix = ".naim-model-job-";
constexpr std::string_view kJobMetadataSuffix = ".json";
// A node renews the lease of its work every 10 seconds. A node without a sign
// of life in this time lost its deletion.
constexpr long long kLostNodeSeconds = 300;
constexpr std::string_view kDefaultGgufQuantization = "Q8_0";
constexpr std::string_view kVllmFp8ScaleFormat = "vllm/fp8-scales";

struct MultipartGroup {
  std::string root;
  std::string name;
  std::vector<std::string> paths;
  std::uintmax_t size_bytes = 0;
  int part_total = 0;
};

struct PendingDownloadState {
  std::set<std::string> target_paths;
  std::set<std::string> multipart_group_keys;
};

class DownloadStoppedError : public std::runtime_error {
 public:
  DownloadStoppedError() : std::runtime_error("download stopped") {}
};

int RunProcessInternal(
    const std::vector<std::string>& args,
    const std::filesystem::path* output_path) {
  if (args.empty()) {
    return 1;
  }
  std::vector<const char*> raw_args;
  raw_args.reserve(args.size() + 1);
  for (const auto& arg : args) {
    raw_args.push_back(arg.c_str());
  }
  raw_args.push_back(nullptr);
#if defined(_WIN32)
  if (output_path != nullptr) {
    return 127;
  }
  const intptr_t result = _spawnv(_P_WAIT, raw_args.front(), raw_args.data());
  return result < 0 ? 127 : static_cast<int>(result);
#else
  const pid_t pid = fork();
  if (pid < 0) {
    return 127;
  }
  if (pid == 0) {
    if (output_path != nullptr) {
      const int output_fd = open(
          output_path->c_str(),
          O_WRONLY | O_CREAT | O_TRUNC,
          S_IRUSR | S_IWUSR);
      if (output_fd < 0 || dup2(output_fd, STDOUT_FILENO) < 0) {
        _exit(127);
      }
      close(output_fd);
    }
    std::vector<char*> argv;
    argv.reserve(raw_args.size());
    for (const char* arg : raw_args) {
      argv.push_back(const_cast<char*>(arg));
    }
    execv(argv.front(), argv.data());
    _exit(127);
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) {
    return 127;
  }
  if (WIFEXITED(status)) {
    return WEXITSTATUS(status);
  }
  if (WIFSIGNALED(status)) {
    return 128 + WTERMSIG(status);
  }
  return 1;
#endif
}

int RunProcess(const std::vector<std::string>& args) {
  return RunProcessInternal(args, nullptr);
}

int RunProcessToFile(
    const std::vector<std::string>& args,
    const std::filesystem::path& output_path) {
  return RunProcessInternal(args, &output_path);
}

bool LooksLikeJobMetadataFilename(const std::string& filename) {
  return filename.size() >
             kJobMetadataPrefix.size() + kJobMetadataSuffix.size() &&
         filename.rfind(kJobMetadataPrefix.data(), 0) == 0 &&
         filename.size() >= kJobMetadataSuffix.size() &&
         filename.compare(
             filename.size() - kJobMetadataSuffix.size(),
             kJobMetadataSuffix.size(),
             kJobMetadataSuffix.data()) == 0;
}

bool IsDownloadJobComplete(
    const naim::ModelLibraryDownloadJobRecord& job) {
  if (job.status != "completed") {
    return false;
  }
  if (job.target_paths.empty()) {
    return false;
  }
  for (const auto& target_path_text : job.target_paths) {
    const std::filesystem::path target_path(target_path_text);
    std::error_code error;
    if (!std::filesystem::exists(target_path, error) || error) {
      return false;
    }
    error.clear();
    if (std::filesystem::exists(target_path.string() + ".part", error) || error) {
      return false;
    }
  }
  return true;
}

std::optional<std::string> SealHuggingFaceTokenForDownload(
    naim::ControllerStore& store,
    const naim::ModelLibraryDownloadJobRecord& job,
    const HuggingFaceSettings& hugging_face) {
  if (hugging_face.home.empty() ||
      std::none_of(job.source_urls.begin(), job.source_urls.end(),
                   [](const std::string& url) {
                     return naim::IsHuggingFaceResolveUrl(url);
                   })) {
    return std::nullopt;
  }
  const auto token = naim::ReadHuggingFaceToken(hugging_face);
  if (!token.has_value()) {
    return std::nullopt;
  }
  const auto host = store.LoadRegisteredHost(job.node_name);
  if (!host.has_value() || host->public_key_base64.empty()) {
    throw std::runtime_error(
        "model target host has no public key for Hugging Face login");
  }
  return naim::SealForSigningPublicKeyBase64(*token, host->public_key_base64);
}

bool AllowsModelLibraryStorageRoot(const ModelLibraryNodeSummary& summary) {
  return ModelLibraryNodePlacement::AllowsModelPlacementRole(
      summary.derived_role,
      summary.storage_role_enabled,
      false);
}

std::uintmax_t ExistingDownloadBytesForTarget(
    const std::filesystem::path& target_path) {
  std::error_code error;
  if (std::filesystem::exists(target_path, error) && !error) {
    return std::filesystem::file_size(target_path, error);
  }
  error.clear();
  const std::filesystem::path part_path = target_path.string() + ".part";
  if (std::filesystem::exists(part_path, error) && !error) {
    return std::filesystem::file_size(part_path, error);
  }
  return 0;
}

std::uintmax_t ExistingDownloadBytesForJob(
    const naim::ModelLibraryDownloadJobRecord& job) {
  std::uintmax_t total = 0;
  for (const auto& target_path_text : job.target_paths) {
    total += ExistingDownloadBytesForTarget(std::filesystem::path(target_path_text));
  }
  return total;
}

struct HuggingFaceRepoFile {
  std::string path;
  std::uintmax_t size_bytes = 0;
};

bool IsSafeRelativePath(const std::string& value) {
  if (value.empty()) {
    return false;
  }
  const std::filesystem::path relative(value);
  if (relative.has_root_path()) {
    return false;
  }
  for (const auto& part : relative) {
    if (part == "." || part == "..") {
      return false;
    }
  }
  return true;
}

std::string LowercaseAscii(std::string value) {
  std::transform(
      value.begin(),
      value.end(),
      value.begin(),
      [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return value;
}

std::string FetchUrlTextWithCurl(const std::string& url) {
  if (!naim::ModelDownloadSourceAllowed(url))
    throw std::runtime_error("Repository origin is not allowed.");
  const std::filesystem::path temp_path =
      std::filesystem::temp_directory_path() /
      ("naim-hf-tree-" + std::to_string(naim::platform::CurrentProcessId()) +
       "-" + std::to_string(std::time(nullptr)) + ".json");
  if (RunProcess({
          "/usr/bin/curl", "--disable", "--globoff", "--proto", "=http,https,file",
          "--proto-redir", "=http,https", "--max-redirs", naim::ModelDownloadRedirectLimit(),
          "-fsSL",
          "--connect-timeout",
          "10",
          "--max-time",
          "60",
          "--output",
          temp_path.string(),
          "--", url,
      }) != 0) {
    std::error_code cleanup_error;
    std::filesystem::remove(temp_path, cleanup_error);
    throw std::runtime_error("failed to fetch Hugging Face repository metadata");
  }
  std::ifstream input(temp_path);
  if (!input) {
    throw std::runtime_error("failed to read Hugging Face repository metadata");
  }
  const std::string text((std::istreambuf_iterator<char>(input)),
                         std::istreambuf_iterator<char>());
  std::error_code cleanup_error;
  std::filesystem::remove(temp_path, cleanup_error);
  return text;
}

bool IsHuggingFaceRuntimeFile(const std::string& path) {
  const std::string lower = LowercaseAscii(path);
  const std::filesystem::path parsed(path);
  const std::string filename = LowercaseAscii(parsed.filename().string());
  if (!IsSafeRelativePath(path)) {
    return false;
  }
  if (lower.ends_with(".safetensors") || lower.ends_with(".safetensors.index.json")) {
    return true;
  }
  if (filename == "config.json" || filename == "generation_config.json" ||
      filename == "tokenizer.json" || filename == "tokenizer_config.json" ||
      filename == "special_tokens_map.json" || filename == "chat_template.jinja" ||
      filename == "preprocessor_config.json" || filename == "processor_config.json" ||
      filename == "video_preprocessor_config.json" || filename == "vocab.json" ||
      filename == "merges.txt" || filename == "sentencepiece.bpe.model" ||
      filename == "spiece.model" || filename == "tokenizer.model" ||
      // ModelOpt and Inkling 2 checkpoints keep per-tensor precision here;
      // vLLM cannot load their quantized weights without it.
      filename == "hf_quant_config.json") {
    return true;
  }
  return filename.ends_with(".tiktoken") || filename.ends_with(".py");
}

std::vector<HuggingFaceRepoFile> ResolveHuggingFaceRepoFiles(
    const std::string& repo,
    const std::string& revision,
    const HuggingFaceSettings& hugging_face) {
  json payload;
  if (const auto hugging_face_cli = naim::FindHuggingFaceCli(hugging_face);
      hugging_face_cli.has_value()) {
    const std::filesystem::path temp_path =
        std::filesystem::temp_directory_path() /
        ("naim-hf-files-" +
         std::to_string(naim::platform::CurrentProcessId()) + "-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".json");
    auto command = naim::HuggingFaceCliCommand(hugging_face, *hugging_face_cli);
    command.insert(
        command.end(), {"models", "list", repo, "-R", "--revision", revision, "--json"});
    const int result = RunProcessToFile(command, temp_path);
    if (result != 0) {
      std::error_code cleanup_error;
      std::filesystem::remove(temp_path, cleanup_error);
      throw std::runtime_error(
          "Hugging Face client could not read repository metadata; "
          "verify model access and service authentication");
    }
    try {
      std::ifstream input(temp_path);
      if (!input) {
        throw std::runtime_error("failed to read Hugging Face client output");
      }
      input >> payload;
    } catch (...) {
      std::error_code cleanup_error;
      std::filesystem::remove(temp_path, cleanup_error);
      throw;
    }
    std::error_code cleanup_error;
    std::filesystem::remove(temp_path, cleanup_error);
  } else {
    const std::string tree_url =
        "https://huggingface.co/api/models/" + repo + "/tree/" + revision +
        "?recursive=1";
    payload = json::parse(FetchUrlTextWithCurl(tree_url));
  }
  if (!payload.is_array()) {
    throw std::runtime_error("Hugging Face repository metadata must be an array");
  }
  std::vector<HuggingFaceRepoFile> files;
  bool has_config = false;
  bool has_weight = false;
  for (const auto& item : payload) {
    if (!item.is_object()) {
      continue;
    }
    const std::string item_type = item.value("type", std::string{});
    if (!item_type.empty() && item_type != "file") {
      continue;
    }
    const std::string path = item.value("path", std::string{});
    if (!IsHuggingFaceRuntimeFile(path)) {
      continue;
    }
    HuggingFaceRepoFile file;
    file.path = path;
    if (item.contains("size") && item.at("size").is_number_unsigned()) {
      file.size_bytes = item.at("size").get<std::uintmax_t>();
    }
    has_config = has_config || path == "config.json";
    has_weight = has_weight || LowercaseAscii(path).ends_with(".safetensors");
    files.push_back(std::move(file));
  }
  if (!has_config || !has_weight) {
    throw std::runtime_error(
        "Hugging Face repository must expose config.json and safetensors weights");
  }
  std::sort(
      files.begin(),
      files.end(),
      [](const HuggingFaceRepoFile& left, const HuggingFaceRepoFile& right) {
        return left.path < right.path;
      });
  return files;
}

// Completed downloads on a node whose output paths are the given item paths
// or are inside them. The catalog shows these downloads when the Controller
// host does not have the files.
std::vector<naim::ModelLibraryDownloadJobRecord> NodeDownloadJobsForItem(
    naim::ControllerStore& store,
    const std::vector<std::string>& item_paths) {
  std::vector<naim::ModelLibraryDownloadJobRecord> result;
  for (const auto& job : store.LoadModelLibraryDownloadJobs()) {
    if (!ModelLibraryJobKind::MakesFiles(job) || job.status != "completed" ||
        job.node_name.empty()) {
      continue;
    }
    std::vector<std::string> job_paths =
        job.retained_output_paths.empty() ? job.target_paths : job.retained_output_paths;
    if (!job.target_root.empty() && !job.target_subdir.empty()) {
      job_paths.push_back(
          (std::filesystem::path(job.target_root) / job.target_subdir).string());
    }
    const bool owns_item = std::any_of(
        job_paths.begin(), job_paths.end(), [&](const std::string& job_path) {
          return std::any_of(
              item_paths.begin(), item_paths.end(), [&](const std::string& item_path) {
                return ModelLibraryPaths::IsWithin(job_path, item_path);
              });
        });
    if (owns_item) {
      result.push_back(job);
    }
  }
  return result;
}

}  // namespace

ModelLibraryService::ModelLibraryService(
    ModelLibrarySupport support,
    ModelToolSettings models,
    HuggingFaceSettings hugging_face,
    std::shared_ptr<const naim::controller::ModelDeletionRuntime> deletion_runtime)
    : support_(std::move(support)),
      state_(std::make_shared<State>()),
      conversion_service_(std::make_shared<ModelConversionService>(
          std::filesystem::path{}, models)),
      library_roots_(std::move(models.library_roots)),
      hugging_face_(std::move(hugging_face)),
      deletion_runtime_(std::move(deletion_runtime)) {}

json ModelLibraryService::BuildHuggingFaceAuthPayload() const {
  const auto username = naim::ReadHuggingFaceUsername(hugging_face_);
  return json{{"connected", username.has_value()},
              {"username", username.value_or(std::string{})}};
}

ServiceResult ModelLibraryService::SetHuggingFaceAuth(const json& body) const {
  const std::string token =
      body.is_object() && body.contains("token") && body.at("token").is_string()
          ? body.at("token").get<std::string>()
          : std::string{};
  if (token.size() < 20 || token.size() > 4096 || token.rfind("hf_", 0) != 0) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest, json{{"status", "bad_request"},
                  {"message", "Enter a Hugging Face access token"}}};
  }
  try {
    const auto username = naim::StoreHuggingFaceToken(hugging_face_, token);
    return ServiceResult{
        ServiceOutcome::Ok, json{{"connected", true}, {"username", username}}};
  } catch (const std::exception&) {
    return ServiceResult{
        ServiceOutcome::Unauthorized, json{{"status", "authentication_failed"},
                  {"message", "Hugging Face rejected the token or is unavailable"}}};
  }
}

json ModelLibraryService::BuildPayload(const std::string& db_path) const {
  ReconcileRemoteDownloadStorageFailover(db_path);
  ResumePersistentJobs(db_path);
  naim::ControllerStore store(db_path);
  store.Initialize();
  {
    std::lock_guard<std::mutex> lock(state_->paths_mutex);
    SettleRemoteDeletions(store);
  }
  const auto roots = DiscoverRoots(db_path);
  const auto entries = ScanEntries(db_path);
  std::map<std::string, ModelLibraryNodeSummary> node_summaries;
  for (const auto& host : store.LoadRegisteredHosts()) {
    const auto summary = ModelLibraryNodePlacement::BuildSummary(host);
    if (summary.node_name.empty()) {
      continue;
    }
    node_summaries[summary.node_name] = summary;
  }
  json items = json::array();
  for (const auto& entry : entries) {
    std::optional<std::string> node_name;
    for (const auto& [candidate_node_name, summary] : node_summaries) {
      if (summary.storage_root.empty()) {
        continue;
      }
      if (!AllowsModelLibraryStorageRoot(summary)) {
        continue;
      }
      if (NormalizePathString(std::filesystem::path(summary.storage_root)) == entry.root) {
        node_name = candidate_node_name;
        break;
      }
    }
    items.push_back(json{
        {"path", entry.path},
        {"name", entry.name},
        {"kind", entry.kind},
        {"format", entry.format},
        {"quantization", entry.quantization},
        {"quantized_from_path",
         entry.quantized_from_path.empty() ? json(nullptr)
                                           : json(entry.quantized_from_path)},
        {"root", entry.root},
        {"paths", entry.paths},
        {"size_bytes", entry.size_bytes},
        {"part_count", entry.part_count},
        {"referenced_by", entry.referenced_by},
        {"deletable", entry.deletable},
        {"node_name", node_name.has_value() ? json(*node_name) : json(nullptr)},
    });
  }
  std::set<std::string> deleted_artifacts;
  for (const auto &artifact : naim::controller::TrainingArtifacts(store).List())
    if (artifact.value("lifecycle", std::string{}) == "deleted")
      deleted_artifacts.insert(artifact.at("sha256"));
  // Training owns these artifacts and their retention. Library exposes the
  // selected model location and the verified storage archive without scanning
  // logs, checkpoints or dataset files as models.
  json saved_models = json::array();
  std::map<std::string, std::string> measured_quantizations;
  if (const auto retained =
          store.LoadControllerSetting("model_library.retained_models"))
    for (const auto &result : json::parse(*retained))
      saved_models.push_back({{"result", result}, {"source_run_id", ""}});
  for (const auto& record : store.LoadModelTrainingRuns()) {
    const auto run = json::parse(record.payload_json);
    if (!run.contains("graph") || run.value("hidden", false)) continue;
    for (const auto& stage : run.at("stages")) {
      auto result = stage.value("result", json::object());
      if (result.value("kind", std::string{}) == "report" &&
          result.value("format", std::string{}) == "naim-model-report-v1" &&
          result.value("complete", false)) {
        const auto& quantization = result.at("package").at("quantization");
        const auto sha = result.at("model").value("sha256", std::string{});
        if (!sha.empty() && quantization.is_string()) {
          measured_quantizations[sha] = quantization.get<std::string>();
        }
      }
      if (deleted_artifacts.contains(result.value("sha256", std::string{}))) continue;
      if (!result.contains("library_run_id") || !result.contains("model_path")) continue;
      result["library_name"] =
          result.value("library_name", run.value("output_name", std::string{}));
      saved_models.push_back(
          {{"result", result}, {"source_run_id", run.at("id")}});
    }
  }
  for (const auto &saved : saved_models) {
    auto result = saved.at("result");
    if (deleted_artifacts.contains(result.value("sha256", std::string{})))
      continue;
    if (result.value("quantization", std::string{}).empty()) {
      const auto measured =
          measured_quantizations.find(result.value("sha256", std::string{}));
      if (measured != measured_quantizations.end())
        result["quantization"] = measured->second;
    }
    bool copy_available = true;
    if (result.value("artifact_contract_version", 0) == 2 &&
        result.contains("sha256")) {
      try {
        const auto copy = naim::controller::TrainingArtifacts(store).Resolve(
            result.at("sha256"), result.value("node_name", std::string{}),
            false);
        result["model_path"] = copy.at("path");
        result["node_name"] = copy.at("node_name");
        result["storage_publication"] = copy.at("storage_publication");
      } catch (const std::exception &) {
        copy_available = false;
      }
    }
    const auto model_path = result.at("model_path").get<std::string>();
    auto existing =
        std::find_if(items.begin(), items.end(), [&](const json &item) {
          return item.at("path") == model_path;
        });
    if (existing != items.end()) {
      if (existing->value("quantization", std::string{}).empty() &&
          !result.value("quantization", std::string{}).empty())
        (*existing)["quantization"] = result.at("quantization");
      if (saved.at("source_run_id") != "")
        (*existing)["source_run_id"] = saved.at("source_run_id");
      (*existing)["sha256"] = result.value("sha256", std::string{});
      (*existing)["acceptance"] = result.value("acceptance", json::object());
      (*existing)["model_status"] = (*existing)["acceptance"].value(
          "status", std::string("experimental"));
      (*existing)["automatic_selection_eligible"] =
          copy_available && (*existing)["acceptance"].value(
                                "automatic_selection_eligible", false);
      (*existing)["copy_available"] = copy_available;
      continue;
    }
    items.push_back(json{
        {"path", model_path},
        {"sha256", result.value("sha256", std::string{})},
        {"name", result.value("library_name", std::string{})},
        {"kind",
         result.value("artifact_type", std::string{}) == "asr" ? "speech-model"
         : result.value("artifact_type", std::string{}) == "model" ? "directory"
                                                                   : "adapter"},
        {"format",
         result.value("artifact_type", std::string{}) == "asr" ? "asr"
         : result.value("artifact_type", std::string{}) == "model"
             ? result.value("model_format", std::string("model-directory"))
             : "training-adapter"},
        {"root", std::filesystem::path(model_path).parent_path().string()},
        {"paths", json::array({model_path})},
        {"size_bytes",
         result.value("size_bytes",
                      result.value("model_size_bytes", std::uint64_t{0}))},
        {"quantization", result.value("quantization", std::string{})},
        {"part_count", 1},
        {"referenced_by", json::array()},
        {"deletable", false},
        {"copy_available", copy_available},
        {"node_name", result.value("node_name", std::string{})},
        {"source_run_id", saved.at("source_run_id")},
        {"storage_publication",
         result.value("storage_publication", json::object())},
        {"acceptance", result.value("acceptance", json::object())},
        {"model_status", result.value("acceptance", json::object())
                             .value("status", std::string("experimental"))},
        {"automatic_selection_eligible",
         copy_available && result.value("acceptance", json::object())
                               .value("automatic_selection_eligible", false)}});
    if (saved.at("source_run_id") == "")
      items.back().erase("source_run_id");
  }
  json jobs = json::array();
  for (const auto& job : store.LoadModelLibraryDownloadJobs()) {
    if (job.hidden) {
      continue;
    }
    jobs.push_back(BuildJobPayload(job));
  }
  json nodes = json::array();
  for (const auto& [node_name, summary] : node_summaries) {
    nodes.push_back(json{
        {"node_name", node_name},
        {"registration_state", summary.registration_state},
        {"session_state", summary.session_state},
        {"derived_role", summary.derived_role.empty() ? json(nullptr) : json(summary.derived_role)},
        {"role_eligible",
         ModelLibraryNodePlacement::AllowsModelPlacementRole(
             summary.derived_role,
             summary.storage_role_enabled,
             false)},
        {"storage_role_enabled", summary.storage_role_enabled},
        {"role_reason", summary.role_reason.empty() ? json(nullptr) : json(summary.role_reason)},
        {"storage_root", summary.storage_root.empty() ? json(nullptr) : json(summary.storage_root)},
        {"storage_total_bytes",
         summary.has_storage_capacity ? json(summary.storage_total_bytes) : json(nullptr)},
        {"storage_free_bytes",
         summary.has_storage_capacity ? json(summary.storage_free_bytes) : json(nullptr)},
    });
  }
  naim::controller::ModelLibraryMetadata(db_path).Apply(items);
  for (auto& item : items) {
    const auto service = naim::controller::LibraryModel(item).VoiceService();
    item["voice_service"] = service ? json(*service) : json(nullptr);
  }
  return json{{"items", items}, {"roots", roots}, {"jobs", jobs}, {"nodes", nodes}};
}

nlohmann::json ModelLibraryService::BuildJobsPayload(const std::string& db_path) const {
  ReconcileRemoteDownloadStorageFailover(db_path);
  ResumePersistentJobs(db_path);
  naim::ControllerStore store(db_path);
  store.Initialize();
  {
    std::lock_guard<std::mutex> lock(state_->paths_mutex);
    SettleRemoteDeletions(store);
  }
  json jobs = json::array();
  for (const auto& job : store.LoadModelLibraryDownloadJobs()) {
    if (job.hidden) {
      continue;
    }
    jobs.push_back(BuildJobPayload(job));
  }
  return json{
      {"jobs", jobs},
      {"generated_at", support_.utc_now_sql_timestamp()},
  };
}

ServiceResult ModelLibraryService::UpdateMetadata(
    const std::string &db_path, const json &body) const {
  try {
    const auto id = body.at("model_id").get<std::string>();
    const auto items = BuildPayload(db_path).at("items");
    if (std::none_of(items.begin(), items.end(), [&](const json &item) { return item.at("id") == id; }))
      return ServiceResult{ServiceOutcome::NotFound, {{"message", "Model not found."}}};
    return ServiceResult{ServiceOutcome::Ok,
      naim::controller::ModelLibraryMetadata(db_path).Update(id, body.at("revision"), body.at("metadata"))};
  } catch (const std::exception &error) {
    return ServiceResult{ServiceOutcome::Unprocessable, {{"message", error.what()}}};
  }
}

ServiceResult ModelLibraryService::DeleteEntryByPath(
    const std::string& db_path,
    const std::string& path) const {
  if (path.empty() || !IsUsableAbsoluteHostPath(path)) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "path must be an absolute host path"}}};
  }
  const auto normalized_path = NormalizePathString(path);
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto answer = [this](const ModelLibraryDownloadJob& job, const std::string& message) {
    return ServiceResult{
        ServiceOutcome::Accepted,
        json{{"status", job.status},
             {"message", message},
             {"path", ModelDeletionJob::ItemPath(job)},
             {"paths", job.target_paths},
             {"job", BuildJobPayload(job)}}};
  };
  std::unique_lock<std::mutex> lock(state_->paths_mutex);
  SettleRemoteDeletions(store);
  auto jobs = store.LoadModelLibraryDownloadJobs();
  // The files can be gone while the job still runs.
  const auto same = std::ranges::find_if(jobs, [&](const ModelLibraryDownloadJob& job) {
    return ModelDeletionJob::IsActive(job) &&
           ModelDeletionJob::ItemPath(job) == normalized_path;
  });
  if (same != jobs.end()) {
    return answer(*same, "The deletion of this model is not finished yet.");
  }
  const auto entries = ScanEntries(db_path);
  const auto it = std::find_if(
      entries.begin(),
      entries.end(),
      [&](const ModelLibraryEntry& entry) {
        return entry.path == normalized_path;
      });
  if (it == entries.end()) {
    return ServiceResult{
        ServiceOutcome::NotFound,
        json{{"status", "not_found"}, {"message", "model entry not found"}}};
  }
  const ModelUsage usage(store);
  const auto planes = it->deletable ? usage.Planes(it->paths) : it->referenced_by;
  if (!it->deletable || !planes.empty()) {
    return ServiceResult{
        ServiceOutcome::Conflict,
        json{{"status", "conflict"},
             {"message", "model is referenced by one or more planes"},
             {"referenced_by", planes}}};
  }
  if (const auto training_job = usage.TrainingJob(it->paths)) {
    return ServiceResult{
        ServiceOutcome::Conflict,
        json{{"status", "conflict"},
             {"message", "This model is used by unfinished training."},
             {"job_id", *training_job}}};
  }
  if (const auto saved = naim::controller::SavedTrainingModels(store).FindOverlap(it->paths)) {
    return ServiceResult{
        ServiceOutcome::Conflict,
        json{{"code", "path_has_a_saved_training_model"},
             {"message", "The path has files of the saved training model " + saved->name +
                             ". Only the deletion of that model can remove them."},
             {"sha256", saved->sha256}}};
  }
  for (const auto& job : jobs) {
    const bool deletion = ModelDeletionJob::IsActive(job);
    const bool writer = ModelLibraryJobKind::MakesFiles(job) &&
                        (job.status == "queued" || job.status == "running" ||
                         job.status == "stopping");
    if ((deletion || writer) &&
        ModelLibraryPaths::Overlap(
            deletion ? job.target_paths : ModelDeletionJob::PathsOf(job), it->paths)) {
      return ServiceResult{
          ServiceOutcome::Conflict,
          json{{"status", "conflict"},
               {"message", "An unfinished " + ModelLibraryJobKind::Of(job) +
                               " job uses files of this model."},
               {"job", BuildJobPayload(job)}}};
    }
  }

  ModelLibraryDownloadJob job;
  job.id = GenerateJobId();
  job.job_kind = ModelLibraryJobKind::kDeletion;
  job.model_id = it->name;
  job.target_root = it->root;
  job.target_paths = it->paths;
  job.desired_output_format = it->format;
  job.bytes_total = it->size_bytes;
  job.part_count = it->part_count;
  job.created_at = support_.utc_now_sql_timestamp();
  job.updated_at = job.created_at;

  if (ModelLibraryPaths::AnyExists(it->paths)) {
    try {
      job.source_urls = ModelLibraryPaths::Files(it->paths);
    } catch (const std::filesystem::filesystem_error& error) {
      return ServiceResult{
          ServiceOutcome::InternalError,
          json{{"status", "internal_error"}, {"message", error.what()}}};
    }
    const auto resolved_paths = ResolvePaths(it->paths);
    store.UpsertModelLibraryDownloadJob(job);
    lock.unlock();
    try {
      deletion_runtime_->Start([service = *this, db_path, id = job.id, resolved_paths] {
        service.RunLocalDeletion(db_path, id, resolved_paths);
      });
    } catch (const std::system_error& error) {
      FinishLocalDeletion(store, job, error.what());
      return ServiceResult{
          ServiceOutcome::InternalError,
          json{{"status", "internal_error"}, {"message", error.what()}}};
    }
    return answer(job, "The Controller deletes the model files.");
  }

  // The files are on another node. A local remove of a missing path does not
  // fail, so only the Hostd of that node can delete them.
  std::map<std::string, std::vector<std::string>> job_ids_by_node;
  for (const auto& node_job : NodeDownloadJobsForItem(store, it->paths)) {
    job_ids_by_node[node_job.node_name].push_back(node_job.id);
  }
  if (job_ids_by_node.empty()) {
    return ServiceResult{
        ServiceOutcome::NotFound,
        json{{"status", "not_found"},
             {"message",
              "the model files are not on the Controller host, and no node "
              "has a completed download of them"}}};
  }
  if (job_ids_by_node.size() > 1) {
    return ServiceResult{
        ServiceOutcome::Conflict,
        json{{"status", "conflict"},
             {"message", "more than one node has downloads of this model"}}};
  }
  const auto& [node_name, job_ids] = *job_ids_by_node.begin();
  job.node_name = node_name;
  store.UpsertModelLibraryDownloadJob(job);
  auto result = QueueRemoteDelete(store, node_name, it->path, it->paths, job_ids, job.id);
  result.payload["job"] = BuildJobPayload(job);
  return result;
}

std::vector<std::string> ModelLibraryService::ResolvePaths(
    const std::vector<std::string>& paths) {
  std::vector<std::string> resolved;
  for (const auto& path : paths) {
    std::error_code error;
    resolved.push_back(std::filesystem::weakly_canonical(path, error).string());
  }
  return resolved;
}

std::string ModelLibraryService::RefuseLocalDeletion(
    const std::string& db_path,
    naim::ControllerStore& store,
    const ModelLibraryDownloadJob& job,
    const std::vector<std::string>& resolved_paths) const {
  const ModelUsage usage(store);
  if (const auto planes = usage.Planes(job.target_paths); !planes.empty()) {
    return "The plane " + planes.front() + " uses this model now.";
  }
  if (const auto training_job = usage.TrainingJob(job.target_paths)) {
    return "The training job " + *training_job + " uses this model now.";
  }
  if (const auto saved =
          naim::controller::SavedTrainingModels(store).FindOverlap(job.target_paths)) {
    return "The path has files of the saved training model " + saved->name + " now.";
  }
  if (ResolvePaths(job.target_paths) != resolved_paths ||
      ModelLibraryPaths::Files(job.target_paths) != job.source_urls) {
    return "The files of the model changed after the request.";
  }
  // The catalog also knows a plane that names only the first part of the name.
  const auto entries = ScanEntries(db_path);
  const auto entry = std::ranges::find(
      entries, ModelDeletionJob::ItemPath(job), &ModelLibraryEntry::path);
  if (entry == entries.end() || entry->paths != job.target_paths) {
    return "The model changed after the request.";
  }
  return entry->deletable ? "" : "A plane uses this model now.";
}

void ModelLibraryService::RunLocalDeletion(
    const std::string& db_path,
    const std::string& job_id,
    const std::vector<std::string>& resolved_paths) const {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    auto job = store.LoadModelLibraryDownloadJob(job_id);
    if (!job || !ModelDeletionJob::IsActive(*job)) {
      return;
    }
    std::string failure;
    try {
      job->status = "running";
      job->phase = "running";
      job->updated_at = support_.utc_now_sql_timestamp();
      store.UpsertModelLibraryDownloadJob(*job);

      failure = RefuseLocalDeletion(db_path, store, *job, resolved_paths);
      for (const auto& file : job->source_urls) {
        if (!failure.empty()) {
          break;
        }
        std::error_code error;
        deletion_runtime_->Remove(file, error);
        if (error) {
          failure = "Could not delete " + file + ": " + error.message();
        }
      }
      for (const auto& path : job->target_paths) {
        std::error_code error;
        // Only empty folders are left. A file that came later is not deleted.
        if (failure.empty() && std::filesystem::is_directory(
                                   std::filesystem::symlink_status(path, error))) {
          RemoveEmptyFolders(path);
          if (std::filesystem::exists(path)) {
            failure = "The folder " + path + " has new files.";
          }
        }
      }
    } catch (const std::exception& error) {
      failure = error.what();
    }
    FinishLocalDeletion(store, *job, failure);
  } catch (const std::exception& error) {
    // The database does not answer. The next start of the Controller ends the job.
    std::cerr << "model deletion " << job_id << " could not store its result: "
              << error.what() << '\n';
  }
}

void ModelLibraryService::RemoveEmptyFolders(const std::filesystem::path& root) const {
  std::vector<std::filesystem::path> folders{root};
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
    if (std::filesystem::is_directory(entry.symlink_status())) {
      folders.push_back(entry.path());
    }
  }
  // A folder comes after its parent, so the last one goes first.
  for (auto folder = folders.rbegin(); folder != folders.rend(); ++folder) {
    std::error_code error;
    deletion_runtime_->Remove(*folder, error);
  }
}

void ModelLibraryService::FinishLocalDeletion(
    naim::ControllerStore& store,
    ModelLibraryDownloadJob job,
    const std::string& failure) const {
  const auto remaining = ModelLibraryPaths::Existing(job.source_urls);
  // The catalog shows the model of a download record as complete, without a look
  // at its files. So the record goes when one of its files was deleted.
  const auto was_deleted = [&](const std::string& path) {
    return std::ranges::contains(job.source_urls, path) &&
           !std::ranges::contains(remaining, path);
  };
  for (const auto& download : NodeDownloadJobsForItem(store, job.target_paths)) {
    if (failure.empty() || std::ranges::any_of(download.target_paths, was_deleted)) {
      RemoveDownloadJobMetadata(download);
      store.DeleteModelLibraryDownloadJob(download.id);
    }
  }
  if (failure.empty()) {
    ModelDeletionJob::Complete(job, support_.utc_now_sql_timestamp());
  } else {
    ModelDeletionJob::Fail(job, failure, remaining, support_.utc_now_sql_timestamp());
  }
  store.UpsertModelLibraryDownloadJob(job);
}

void ModelLibraryService::EndInterruptedJobs(const std::string& db_path) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  std::lock_guard<std::mutex> lock(state_->paths_mutex);
  for (auto job : store.LoadModelLibraryDownloadJobs()) {
    if (ModelLibraryJobKind::MakesFiles(job) && job.node_name.empty() &&
        job.status == "stopping") {
      // Its work ended with the previous process.
      job.status = "stopped";
      job.phase = "stopped";
      job.updated_at = support_.utc_now_sql_timestamp();
      store.UpsertModelLibraryDownloadJob(job);
      PersistDownloadJobMetadata(job);
      continue;
    }
    if (!ModelDeletionJob::IsActive(job)) {
      continue;
    }
    if (job.node_name.empty()) {
      FinishLocalDeletion(store, job, "The Controller stopped before the deletion was finished.");
      continue;
    }
    const auto assignment = LoadDeletionAssignment(store, job);
    if (assignment && assignment->status == naim::HostAssignmentStatus::Pending) {
      const std::string reason = "The Controller stopped before the node started the deletion.";
      store.SupersedeHostAssignmentsForPlane(assignment->plane_name, reason);
      ModelDeletionJob::Fail(job, reason, {}, support_.utc_now_sql_timestamp());
    } else {
      // The node could not send a sign of life while the Controller was off.
      job.updated_at = support_.utc_now_sql_timestamp();
    }
    store.UpsertModelLibraryDownloadJob(job);
  }
  SettleRemoteDeletions(store);
}

std::string ModelLibraryService::DeletionAssignmentPlane(const std::string& item_path) {
  return "model-library-delete:" + naim::ComputeSha256Hex(item_path).substr(0, 16);
}

std::optional<naim::HostAssignment> ModelLibraryService::LoadDeletionAssignment(
    const naim::ControllerStore& store,
    const ModelLibraryDownloadJob& job) {
  std::optional<naim::HostAssignment> result;
  for (const auto& assignment : store.LoadHostAssignments(
           job.node_name, std::nullopt,
           DeletionAssignmentPlane(ModelDeletionJob::ItemPath(job)))) {
    const auto payload = json::parse(assignment.desired_state_json, nullptr, false);
    if (payload.is_object() && payload.value("deletion_job_id", std::string{}) == job.id) {
      result = assignment;
    }
  }
  return result;
}

void ModelLibraryService::SettleRemoteDeletions(naim::ControllerStore& store) const {
  for (auto job : store.LoadModelLibraryDownloadJobs()) {
    if (!ModelDeletionJob::IsActive(job) || job.node_name.empty()) {
      continue;
    }
    const auto assignment = LoadDeletionAssignment(store, job);
    if (!assignment) {
      ModelDeletionJob::Fail(job, "The node did not get the deletion.", {},
                             support_.utc_now_sql_timestamp());
      store.UpsertModelLibraryDownloadJob(job);
      continue;
    }
    if (assignment->status != naim::HostAssignmentStatus::Pending &&
        assignment->status != naim::HostAssignmentStatus::Claimed) {
      ApplyRemoteDeleteResult(store, *assignment,
                              assignment->status == naim::HostAssignmentStatus::Applied,
                              assignment->status_message);
      continue;
    }
    std::string reason;
    const bool silent =
        ControllerTimeSupport::HeartbeatAgeSeconds(job.updated_at).value_or(0) > kLostNodeSeconds;
    if (assignment->status == naim::HostAssignmentStatus::Pending &&
        assignment->attempt_count >= assignment->max_attempts) {
      // The answer with the assignment did not go out, and no attempt is left.
      reason = assignment->status_message;
    } else if (silent && job.status == "running") {
      reason = "The node gave no sign of life.";
    } else if (silent) {
      // A connected node can have other work first.
      const auto host = store.LoadRegisteredHost(job.node_name);
      if (!host || !ModelLibraryNodePlacement::HasFreshSession(
                       ModelLibraryNodePlacement::BuildSummary(*host))) {
        reason = "The node is not connected.";
      }
    }
    if (!reason.empty()) {
      store.SupersedeHostAssignmentsForPlane(assignment->plane_name, reason);
      ApplyRemoteDeleteResult(store, *assignment, false, reason);
    }
  }
}

std::optional<ServiceResult> ModelLibraryService::RefuseDuringDeletion(
    const naim::ControllerStore& store,
    const ModelLibraryDownloadJob& job) const {
  const auto paths = ModelDeletionJob::PathsOf(job);
  for (const auto& deletion : store.LoadModelLibraryDownloadJobs()) {
    if (ModelDeletionJob::IsActive(deletion) &&
        ModelLibraryPaths::Overlap(paths, deletion.target_paths)) {
      return ServiceResult{
          ServiceOutcome::Conflict,
          json{{"status", "conflict"},
               {"message", "The deletion of " + ModelDeletionJob::ItemPath(deletion) +
                               " is not finished yet."},
               {"job", BuildJobPayload(deletion)}}};
    }
  }
  return std::nullopt;
}

std::optional<ServiceResult> ModelLibraryService::StoreNewJob(
    naim::ControllerStore& store,
    const ModelLibraryDownloadJob& job) const {
  std::lock_guard<std::mutex> lock(state_->paths_mutex);
  SettleRemoteDeletions(store);
  if (auto refusal = RefuseDuringDeletion(store, job)) {
    return refusal;
  }
  store.UpsertModelLibraryDownloadJob(job);
  return std::nullopt;
}

ServiceResult ModelLibraryService::RefuseJobAction(
    const ModelLibraryDownloadJob& job,
    const std::string& action) const {
  return ServiceResult{
      ServiceOutcome::Conflict,
      json{{"status", "conflict"},
           {"message", "A job of the kind " + ModelLibraryJobKind::Of(job) + " cannot be " +
                           action + "."},
           {"job", BuildJobPayload(job)}}};
}

void ModelLibraryService::AddIncompleteEntries(
    const std::vector<ModelLibraryDownloadJob>& jobs,
    std::vector<ModelLibraryEntry>& entries) const {
  for (const auto& job : jobs) {
    if (!ModelLibraryJobKind::IsDeletion(job) || job.status != "failed") {
      continue;
    }
    const auto paths = ModelLibraryPaths::Existing(job.target_paths);
    const bool shown = std::ranges::any_of(entries, [&](const ModelLibraryEntry& entry) {
      return ModelLibraryPaths::Overlap(entry.paths, paths);
    });
    if (paths.empty() || shown) {
      continue;
    }
    ModelLibraryEntry entry;
    entry.path = paths.front();
    entry.name = job.model_id;
    entry.kind = std::filesystem::is_directory(entry.path) ? "directory" : "file";
    entry.format = "incomplete";
    entry.root = job.target_root;
    entry.paths = paths;
    entry.part_count = static_cast<int>(paths.size());
    for (const auto& path : paths) {
      entry.size_bytes += FileSizeIfExists(path).value_or(0);
    }
    entries.push_back(std::move(entry));
  }
}

ServiceResult ModelLibraryService::QueueRemoteDelete(
    naim::ControllerStore& store,
    const std::string& node_name,
    const std::string& item_path,
    const std::vector<std::string>& paths,
    const std::vector<std::string>& job_ids,
    const std::string& deletion_job_id) const {
  naim::HostAssignment assignment;
  assignment.node_name = node_name;
  // One plane name for each item: a second delete of the same item replaces a
  // queued one.
  assignment.plane_name = DeletionAssignmentPlane(item_path);
  assignment.desired_generation = 0;
  // A deletion of a model starts one time. A new try needs a new request.
  assignment.max_attempts = deletion_job_id.empty() ? 3 : 1;
  assignment.assignment_type = "model-library-delete";
  assignment.desired_state_json =
      json{{"item_path", item_path},
           {"paths", paths},
           {"job_ids", job_ids},
           {"deletion_job_id", deletion_job_id}}
          .dump();
  assignment.status_message = "queued model library delete";
  assignment.progress_json =
      json{{"phase", "queued"},
           {"title", "Model delete queued"},
           {"detail", "Waiting for the node to delete the model files."},
           {"percent", 0}}
          .dump();
  store.EnqueueHostAssignments(
      {assignment}, "superseded by a newer model library delete");
  int assignment_id = 0;
  for (const auto& queued : store.LoadHostAssignments(
           node_name, std::nullopt, assignment.plane_name)) {
    assignment_id = std::max(assignment_id, queued.id);
  }
  return ServiceResult{
      ServiceOutcome::Accepted,
      json{{"status", "queued"},
           {"message", "The node " + node_name + " deletes the model files."},
           {"node_name", node_name},
           {"path", item_path},
           {"paths", paths},
           {"assignment_id", assignment_id}}};
}

bool ModelLibraryService::IsStopRequested(
    const naim::ModelLibraryDownloadJobRecord& job) {
  return job.status == "stopping" || job.status == "stopped";
}

std::optional<std::string> ModelLibraryService::BeginRemoteDelete(
    naim::ControllerStore& store,
    const naim::HostAssignment& assignment) {
  const json payload = json::parse(assignment.desired_state_json, nullptr, false);
  if (!payload.is_object()) {
    return "The deletion has no valid content.";
  }
  const auto job_id = payload.value("deletion_job_id", std::string{});
  if (job_id.empty() && payload.value("job_ids", json::array()).empty()) {
    return std::nullopt;  // The partial files of a download that was removed.
  }
  auto job = store.LoadModelLibraryDownloadJob(job_id);
  if (!job || !ModelDeletionJob::IsActive(*job)) {
    return "The deletion has no active job.";
  }
  const ModelUsage usage(store);
  if (const auto planes = usage.Planes(job->target_paths); !planes.empty()) {
    return "The plane " + planes.front() + " uses this model now.";
  }
  if (const auto training_job = usage.TrainingJob(job->target_paths)) {
    return "The training job " + *training_job + " uses this model now.";
  }
  if (const auto saved =
          naim::controller::SavedTrainingModels(store).FindOverlap(job->target_paths)) {
    return "The path has files of the saved training model " + saved->name + " now.";
  }
  if (payload.value("paths", json::array()) != json(job->target_paths)) {
    return "The paths of the deletion are not the accepted paths.";
  }
  job->status = "running";
  job->phase = "running";
  job->updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  store.UpsertModelLibraryDownloadJob(*job);
  return std::nullopt;
}

void ModelLibraryService::ApplyRemoteDeleteProgress(
    naim::ControllerStore& store,
    const naim::HostAssignment& assignment,
    const json& progress) {
  if (progress.contains("model_library_delete")) {
    ApplyRemoteDeleteResult(store, assignment, true, "");
    return;
  }
  // A late report must not change a job that has its result.
  const auto current = store.LoadHostAssignment(assignment.id);
  const json payload = json::parse(assignment.desired_state_json, nullptr, false);
  if (!current || current->status != naim::HostAssignmentStatus::Claimed ||
      !payload.is_object()) {
    return;
  }
  auto job = store.LoadModelLibraryDownloadJob(payload.value("deletion_job_id", std::string{}));
  if (job && ModelDeletionJob::IsActive(*job)) {
    job->updated_at = ControllerTimeSupport::UtcNowSqlTimestamp();
    store.UpsertModelLibraryDownloadJob(*job);
  }
}

void ModelLibraryService::ApplyRemoteDeleteResult(
    naim::ControllerStore& store,
    const naim::HostAssignment& assignment,
    bool applied,
    const std::string& message) {
  const json payload = json::parse(assignment.desired_state_json, nullptr, false);
  if (!payload.is_object()) {
    return;
  }
  if (applied) {
    for (const auto& id : payload.value("job_ids", json::array())) {
      const auto download = id.is_string()
                                ? store.LoadModelLibraryDownloadJob(id.get<std::string>())
                                : std::nullopt;
      if (download && ModelLibraryJobKind::MakesFiles(*download)) {
        store.DeleteModelLibraryDownloadJob(download->id);
      }
    }
  }
  auto job = store.LoadModelLibraryDownloadJob(payload.value("deletion_job_id", std::string{}));
  if (!job || !ModelLibraryJobKind::IsDeletion(*job) || job->status == "completed") {
    return;
  }
  const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
  if (applied) {
    ModelDeletionJob::Complete(*job, now);
  } else if (ModelDeletionJob::IsActive(*job)) {
    ModelDeletionJob::Fail(
        *job, "The node " + assignment.node_name + " did not finish the deletion: " + message,
        {}, now);
  }
  store.UpsertModelLibraryDownloadJob(*job);
}

ServiceResult ModelLibraryService::EnqueueDownload(
    const std::string& db_path,
    const json& body) const {
  std::string target_root = body.value("target_root", std::string{});
  std::string target_node_name = body.value("target_node_name", std::string{});
  std::string target_subdir = body.value("target_subdir", std::string{});
  std::string model_id = body.value("model_id", std::string{});
  const std::string source_type = body.value("source_type", std::string{});
  const std::string source_repo = body.value("source_repo", std::string{});
  const std::string source_revision = body.value("source_revision", std::string("main"));
  const std::string source_url = body.value("source_url", std::string{});
  const std::string transport =
      body.value("transport", std::string(naim::kHuggingFaceXetTransport));
  if (!naim::IsModelDownloadTransport(transport)) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "transport must be xet or http"}}};
  }
  std::vector<std::string> source_urls;
  std::vector<std::string> source_relative_paths;
  if (body.contains("source_urls") && body.at("source_urls").is_array()) {
    source_urls = body.at("source_urls").get<std::vector<std::string>>();
  } else if (!source_url.empty()) {
    source_urls.push_back(source_url);
  }
  std::string detected_source_format;
  if (source_type == "huggingface_repo" || source_type == "huggingface-repo" ||
      source_type == "hf_repo" || source_type == "hf-repo") {
    if (source_repo.empty()) {
      return ServiceResult{
          ServiceOutcome::InvalidRequest,
          json{{"status", "bad_request"},
               {"message", "source_repo is required for huggingface_repo downloads"}}};
    }
    try {
      const auto repo_files =
          ResolveHuggingFaceRepoFiles(source_repo, source_revision, hugging_face_);
      source_urls.clear();
      source_relative_paths.clear();
      source_urls.reserve(repo_files.size());
      source_relative_paths.reserve(repo_files.size());
      for (const auto& file : repo_files) {
        source_urls.push_back(
            "https://huggingface.co/" + source_repo + "/resolve/" + source_revision + "/" +
            file.path);
        source_relative_paths.push_back(file.path);
      }
      detected_source_format = "model-directory";
      if (target_subdir.empty()) {
        target_subdir = source_repo;
      }
      if (model_id.empty()) {
        model_id = naim::controller::HuggingFaceDownload::ModelId(source_repo);
      }
    } catch (const std::exception& error) {
      return ServiceResult{
          ServiceOutcome::InvalidRequest,
          json{{"status", "bad_request"}, {"message", error.what()}}};
    }
  } else {
    detected_source_format = DetectModelSourceFormat(source_urls);
  }
  if (!std::all_of(source_urls.begin(), source_urls.end(), [](const auto& url) {
        return naim::ModelDownloadSourceAllowed(url);
      })) {
    return ServiceResult{ServiceOutcome::InvalidRequest,
                         json{{"status", "bad_request"}, {"message", "Invalid model source"}}};
  }
  std::string requested_output_format = body.value("format", detected_source_format);
  {
    std::string normalized_request = requested_output_format;
    std::transform(
        normalized_request.begin(),
        normalized_request.end(),
        normalized_request.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (normalized_request == "source" || normalized_request == "raw" ||
        normalized_request == "original" || normalized_request == "no-conversion" ||
        normalized_request == "none") {
      requested_output_format = detected_source_format;
    }
  }
  const std::string desired_output_format = NormalizeModelOutputFormat(requested_output_format);
  const std::vector<std::string> quantizations;
  const bool keep_base_gguf = true;
  const bool requires_controller_local_conversion =
      detected_source_format == "safetensors" && desired_output_format == "gguf";
  naim::ControllerStore store(db_path);
  store.Initialize();
  std::optional<std::uintmax_t> required_download_bytes;
  if (!source_urls.empty()) {
    std::uintmax_t total = 0;
    bool complete = true;
    for (const auto& candidate_url : source_urls) {
      if (naim::IsHuggingFaceResolveUrl(candidate_url) &&
          naim::FindHuggingFaceCli(hugging_face_).has_value()) {
        complete = false;
        break;
      }
      const auto content_length = ProbeContentLength(candidate_url);
      if (!content_length.has_value()) {
        complete = false;
        break;
      }
      total += *content_length;
    }
    if (complete) {
      required_download_bytes = total;
    }
  }
  auto apply_target_node =
      [&](const std::string& node_name) -> std::optional<ServiceResult> {
    const auto host = store.LoadRegisteredHost(node_name);
    if (!host.has_value()) {
      return ServiceResult{
          ServiceOutcome::NotFound,
          json{{"status", "not_found"},
               {"message", "target_node_name does not match a registered host"}}};
    }
    const auto summary = ModelLibraryNodePlacement::BuildSummary(*host);
    if (!ModelLibraryNodePlacement::HasFreshSession(summary)) {
      return ServiceResult{
          ServiceOutcome::Conflict,
          json{{"status", "conflict"},
               {"message", "target_node_name must reference a connected registered host"}}};
    }
    if (!ModelLibraryNodePlacement::AllowsModelPlacementRole(
            summary.derived_role,
            summary.storage_role_enabled,
            false)) {
      return ServiceResult{
          ServiceOutcome::Conflict,
          json{{"status", "conflict"},
               {"message", "target_node_name must have storage role enabled or derived_role storage/compute"}}};
    }
    if (summary.storage_root.empty() || !IsUsableAbsoluteHostPath(summary.storage_root)) {
      return ServiceResult{
          ServiceOutcome::Conflict,
          json{{"status", "conflict"},
               {"message", "target_node_name does not advertise a usable storage_root"}}};
    }
    target_node_name = summary.node_name;
    target_root = summary.storage_root;
    if (required_download_bytes.has_value() && summary.has_storage_capacity &&
        summary.storage_free_bytes < *required_download_bytes) {
      return ServiceResult{
          ServiceOutcome::Conflict,
          json{{"status", "conflict"},
               {"message", "target_node_name does not have enough free storage capacity"},
               {"required_bytes", *required_download_bytes},
               {"available_bytes", summary.storage_free_bytes}}};
    }
    return std::nullopt;
  };
  if (!target_node_name.empty()) {
    if (auto error_response = apply_target_node(target_node_name)) {
      return *error_response;
    }
  } else if (!requires_controller_local_conversion) {
    std::vector<ModelLibraryNodeSummary> eligible_nodes;
    for (const auto& host : store.LoadRegisteredHosts()) {
      const auto summary = ModelLibraryNodePlacement::BuildSummary(host);
      if (!ModelLibraryNodePlacement::IsAvailableStorageCandidate(summary)) {
        continue;
      }
      if (summary.storage_root.empty() ||
          !IsUsableAbsoluteHostPath(summary.storage_root)) {
        continue;
      }
      if (required_download_bytes.has_value() && summary.has_storage_capacity &&
          summary.storage_free_bytes < *required_download_bytes) {
        continue;
      }
      eligible_nodes.push_back(summary);
    }
    if (target_root.empty()) {
      const auto selected =
          ModelLibraryNodePlacement::SelectPreferredStorageNode(eligible_nodes);
      if (selected.has_value()) {
        if (auto error_response = apply_target_node(selected->node_name)) {
          return *error_response;
        }
      }
    } else if (IsUsableAbsoluteHostPath(target_root)) {
      std::vector<ModelLibraryNodeSummary> matching_nodes;
      const auto normalized_target_root =
          NormalizePathString(std::filesystem::path(target_root));
      for (const auto& summary : eligible_nodes) {
        if (NormalizePathString(std::filesystem::path(summary.storage_root)) ==
            normalized_target_root) {
          matching_nodes.push_back(summary);
        }
      }
      const auto selected =
          ModelLibraryNodePlacement::SelectPreferredStorageNode(matching_nodes);
      if (selected.has_value()) {
        if (auto error_response = apply_target_node(selected->node_name)) {
          return *error_response;
        }
      }
    }
  }
  if (!IsUsableAbsoluteHostPath(target_root) || !naim::ModelDownloadRootAllowed(target_root)) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "target_node_name or target_root must resolve to an absolute host path"}}};
  }
  if (source_urls.empty()) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "source_url or source_urls is required"}}};
  }
  const bool tts_bundle = desired_output_format == "tts/qwen3-tts";
  if (detected_source_format == "unknown" && !tts_bundle) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "failed to detect source format from source_urls"}}};
  }
  if (desired_output_format != "gguf" && desired_output_format != "safetensors" &&
      desired_output_format != "model-directory" &&
      desired_output_format != "whisper.cpp" && !tts_bundle) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "format must be gguf, safetensors, model-directory, whisper.cpp, tts/qwen3-tts, or source"}}};
  }
  if (detected_source_format == "gguf" && desired_output_format != "gguf" &&
      !tts_bundle) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "gguf sources can only retain GGUF output format"}}};
  }
  if (detected_source_format == "whisper.cpp" && desired_output_format != "whisper.cpp" &&
      !tts_bundle) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "whisper.cpp sources can only retain whisper.cpp output format"}}};
  }

  if (!target_subdir.empty() && !IsSafeRelativePath(target_subdir)) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"}, {"message", "Invalid model destination subdirectory."}}};
  }
  std::filesystem::path destination_root(target_root);
  if (!target_subdir.empty()) {
    destination_root /= target_subdir;
  }

  std::vector<std::string> target_paths;
  try {
    if (detected_source_format == "safetensors" &&
        desired_output_format == "gguf") {
      if (!target_node_name.empty()) {
        return ServiceResult{
            ServiceOutcome::InvalidRequest,
            json{{"status", "bad_request"},
                 {"message", "storage-node downloads cannot run safetensors-to-GGUF conversion yet"}}};
      }
      const std::string job_id = GenerateJobId();
      const std::filesystem::path staging_directory =
          destination_root /
          (std::string(kJobMetadataPrefix) + job_id + "-staging");
      const auto plan = conversion_service_->BuildPlan(ModelConversionService::Request{
          .job_id = job_id,
          .model_id = model_id,
          .destination_root = destination_root,
          .source_urls = source_urls,
          .detected_source_format = detected_source_format,
          .desired_output_format = desired_output_format,
          .quantizations = NormalizeQuantizationValues(quantizations),
          .keep_base_gguf = keep_base_gguf,
          .staging_directory = staging_directory,
      });
      for (const auto& retained_output_path : plan.retained_output_paths) {
        target_paths.push_back(NormalizePathString(retained_output_path));
      }
      ModelLibraryDownloadJob job;
      job.id = job_id;
      job.job_kind = "download";
      job.model_id = model_id;
      job.node_name = target_node_name;
      job.target_root = NormalizePathString(std::filesystem::path(target_root));
      job.target_subdir = target_subdir;
      job.detected_source_format = detected_source_format;
      job.desired_output_format = desired_output_format;
      job.source_urls = source_urls;
      job.target_paths = target_paths;
      job.quantizations = NormalizeQuantizationValues(quantizations);
      job.retained_output_paths = target_paths;
      job.staging_directory = NormalizePathString(plan.staging_directory);
      job.keep_base_gguf = keep_base_gguf;
      job.transport = transport;
      job.part_count = static_cast<int>(source_urls.size());
      job.created_at = support_.utc_now_sql_timestamp();
      job.updated_at = job.created_at;
      if (auto refusal = StoreNewJob(store, job)) {
        return *refusal;
      }
      PersistDownloadJobMetadata(job);
      StartDownloadJob(db_path, job_id);
      return ServiceResult{
          ServiceOutcome::Accepted,
          json{{"status", "accepted"}, {"job", BuildJobPayload(job)}}};
    }
    target_paths.reserve(source_urls.size());
    for (std::size_t index = 0; index < source_urls.size(); ++index) {
      const auto filename =
          index < source_relative_paths.size()
              ? source_relative_paths.at(index)
              :
          source_urls.size() == 1 && body.contains("target_filename") &&
                  body.at("target_filename").is_string() &&
                  !body.at("target_filename").get<std::string>().empty()
              ? body.at("target_filename").get<std::string>()
              : TargetFilenameFromUrl(source_urls.at(index), desired_output_format);
      if (!IsSafeRelativePath(filename)) {
        throw std::runtime_error("download target filename must be a safe relative path");
      }
      target_paths.push_back(NormalizePathString(destination_root / filename));
    }
  } catch (const std::exception& error) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"}, {"message", error.what()}}};
  }

  const std::string job_id = GenerateJobId();
  ModelLibraryDownloadJob job;
  job.id = job_id;
  job.job_kind = "download";
  job.model_id = model_id;
  job.node_name = target_node_name;
  job.target_root = NormalizePathString(std::filesystem::path(target_root));
  job.target_subdir = target_subdir;
  job.detected_source_format = detected_source_format;
  job.desired_output_format = desired_output_format;
  job.source_urls = source_urls;
  job.target_paths = target_paths;
  job.retained_output_paths = target_paths;
  job.quantizations = NormalizeQuantizationValues(quantizations);
  job.keep_base_gguf = keep_base_gguf;
  job.transport = transport;
  job.part_count = static_cast<int>(source_urls.size());
  job.created_at = support_.utc_now_sql_timestamp();
  job.updated_at = job.created_at;
  if (auto refusal = StoreNewJob(store, job)) {
    return *refusal;
  }
  if (!target_node_name.empty()) {
    EnqueueRemoteDownloadAssignment(db_path, job);
    return ServiceResult{
        ServiceOutcome::Accepted,
        json{{"status", "accepted"}, {"job", BuildJobPayload(job)}}};
  }
  PersistDownloadJobMetadata(job);
  StartDownloadJob(db_path, job_id);
  return ServiceResult{
      ServiceOutcome::Accepted,
      json{{"status", "accepted"}, {"job", BuildJobPayload(job)}}};
}

ServiceResult ModelLibraryService::EnqueueQuantization(
    const std::string& db_path,
    const json& body) const {
  const std::string source_path_value = body.value("source_path", std::string{});
  const std::string target_node_name = body.value("target_node_name", std::string{});
  const std::string quantization = Trim(
      body.value("quantization", std::string(kDefaultGgufQuantization)));
  const bool replace_existing = body.value("replace_existing", true);
  if (source_path_value.empty() || !IsUsableAbsoluteHostPath(source_path_value)) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "source_path must be an absolute host path"}}};
  }
  if (quantization.empty()) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "quantization must not be empty"}}};
  }
  const bool vllm_fp8_scale_quantization = ModelQuantization::IsVllmFp8Scale(quantization);
  const auto normalized_quantizations =
      vllm_fp8_scale_quantization
          ? std::vector<std::string>{std::string(ModelQuantization::kVllmFp8Scale)}
          : NormalizeQuantizationValues({quantization});
  if (normalized_quantizations.size() != 1 ||
      (!vllm_fp8_scale_quantization &&
       std::none_of(
           ModelQuantization::kGguf.begin(),
           ModelQuantization::kGguf.end(),
           [&](std::string_view value) { return value == normalized_quantizations.front(); }))) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "quantization must be a single supported value"}}};
  }

  const std::filesystem::path source_path(source_path_value);
  std::error_code error;
  const bool source_is_existing_file =
      std::filesystem::exists(source_path, error) && !error &&
      std::filesystem::is_regular_file(source_path, error) && !error;
  error.clear();
  const bool source_is_existing_directory =
      std::filesystem::exists(source_path, error) && !error &&
      std::filesystem::is_directory(source_path, error) && !error;
  if (!vllm_fp8_scale_quantization &&
      (!source_is_existing_file ||
       !EndsWithIgnoreCase(source_path.filename().string(), ".gguf"))) {
    return ServiceResult{
        ServiceOutcome::NotFound,
        json{{"status", "not_found"},
             {"message", "source GGUF model not found"}}};
  }
  if (vllm_fp8_scale_quantization &&
      (!source_is_existing_directory || !LooksLikeRecognizedModelDirectory(source_path))) {
    return ServiceResult{
        ServiceOutcome::NotFound,
        json{{"status", "not_found"},
             {"message", "source vLLM model directory not found"}}};
  }

  const auto entries = ScanEntries(db_path);
  const auto normalized_source_path = NormalizePathString(source_path);
  const auto entry_it = std::find_if(
      entries.begin(),
      entries.end(),
      [&](const ModelLibraryEntry& entry) {
        if (vllm_fp8_scale_quantization) {
          return entry.kind == "directory" && entry.format == "model-directory" &&
                 entry.path == normalized_source_path;
        }
        return entry.kind == "file" && entry.format == "gguf" && entry.path == normalized_source_path;
      });
  if (entry_it == entries.end()) {
    return ServiceResult{
        ServiceOutcome::NotFound,
        json{{"status", "not_found"},
             {"message",
              vllm_fp8_scale_quantization
                  ? "source vLLM model directory entry not found in model library"
                  : "source GGUF entry not found in model library"}}};
  }
  const auto source_quantization = entry_it->quantization.empty() ? "base" : entry_it->quantization;
  if (!vllm_fp8_scale_quantization && source_quantization != "base") {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"},
             {"message", "only base GGUF models can be quantized"}}};
  }

  naim::ControllerStore store(db_path);
  store.Initialize();
  std::optional<ModelLibraryNodeSummary> source_node_summary;
  for (const auto& host : store.LoadRegisteredHosts()) {
    const auto summary = ModelLibraryNodePlacement::BuildSummary(host);
    if (summary.storage_root.empty() || !IsUsableAbsoluteHostPath(summary.storage_root)) {
      continue;
    }
    if (ModelLibraryNodePlacement::PathBelongsToRoot(
            source_path,
            std::filesystem::path(summary.storage_root))) {
      source_node_summary = summary;
      break;
    }
  }
  if (!target_node_name.empty()) {
    if (!source_node_summary.has_value() || source_node_summary->node_name != target_node_name) {
      return ServiceResult{
          ServiceOutcome::Conflict,
          json{{"status", "conflict"},
               {"message", "target_node_name must match the node that stores source_path"}}};
    }
  }
  if (source_node_summary.has_value()) {
    if (source_node_summary->registration_state != "registered" ||
        source_node_summary->session_state != "connected") {
      return ServiceResult{
          ServiceOutcome::Conflict,
          json{{"status", "conflict"},
               {"message", "quantization source node must be connected"}}};
    }
    if (!ModelLibraryNodePlacement::AllowsModelPlacementRole(
            source_node_summary->derived_role,
            source_node_summary->storage_role_enabled,
            true)) {
      return ServiceResult{
          ServiceOutcome::Conflict,
          json{{"status", "conflict"},
               {"message", "quantization requires source_path to live on a compute node"}}};
    }
  }

  if (vllm_fp8_scale_quantization) {
    std::string output_dir_value = body.value("output_dir", std::string{});
    if (output_dir_value.empty()) {
      output_dir_value = body.value("artifact_path", std::string{});
    }
    if (output_dir_value.empty()) {
      output_dir_value = body.value("target_path", std::string{});
    }
    std::filesystem::path retained_output_directory =
        output_dir_value.empty()
            ? source_path.parent_path() /
                  (source_path.filename().string() + "-vllm-fp8-scales")
            : std::filesystem::path(output_dir_value);
    if (!retained_output_directory.is_absolute() ||
        !IsUsableAbsoluteHostPath(retained_output_directory.string())) {
      return ServiceResult{
          ServiceOutcome::InvalidRequest,
          json{{"status", "bad_request"},
               {"message", "output_dir must be an absolute host path"}}};
    }
    const std::string job_id = GenerateJobId();
    const auto staging_directory =
        retained_output_directory.parent_path() /
        (std::string(kJobMetadataPrefix) + job_id + "-staging");
    try {
      const auto plan = conversion_service_->BuildVllmFp8ScalePlan(
          ModelConversionService::VllmFp8ScaleRequest{
              .job_id = job_id,
              .model_path = source_path,
              .staging_directory = staging_directory,
              .retained_output_directory = retained_output_directory,
              .replace_existing = replace_existing,
          });
      ModelLibraryDownloadJob job;
      job.id = job_id;
      job.job_kind = "quantization";
      job.model_id = entry_it->name + " - vLLM FP8 scales";
      job.node_name = source_node_summary.has_value() ? source_node_summary->node_name
                                                      : target_node_name;
      job.target_root = NormalizePathString(plan.retained_output_directory.parent_path());
      job.target_subdir = plan.retained_output_directory.filename().string();
      job.detected_source_format = "model-directory";
      job.desired_output_format = std::string(kVllmFp8ScaleFormat);
      job.source_urls = {normalized_source_path};
      job.target_paths = {NormalizePathString(plan.retained_artifact_path)};
      job.quantizations = {std::string(ModelQuantization::kVllmFp8Scale)};
      job.retained_output_paths = {NormalizePathString(plan.retained_output_directory)};
      job.current_item = source_path.filename().string();
      job.staging_directory = NormalizePathString(plan.staging_directory);
      job.bytes_total = FileSizeIfExists(source_path);
      job.bytes_done = 0;
      job.part_count = 1;
      job.keep_base_gguf = false;
      job.created_at = support_.utc_now_sql_timestamp();
      job.updated_at = job.created_at;
      if (auto refusal = StoreNewJob(store, job)) {
        return *refusal;
      }
      PersistDownloadJobMetadata(job);
      StartDownloadJob(db_path, job_id);
      return ServiceResult{
          ServiceOutcome::Accepted,
          json{{"status", "accepted"}, {"job", BuildJobPayload(job)}}};
    } catch (const std::exception& calibration_error) {
      return ServiceResult{
          ServiceOutcome::InvalidRequest,
          json{{"status", "bad_request"}, {"message", calibration_error.what()}}};
    }
  }

  const auto base_stem = StripKnownQuantizationSuffix(source_path.stem().string());
  const auto retained_output_path =
      source_path.parent_path() / (base_stem + "-" + normalized_quantizations.front() + ".gguf");
  const std::string job_id = GenerateJobId();
  const auto staging_directory =
      source_path.parent_path() /
      (std::string(kJobMetadataPrefix) + job_id + "-staging");
  try {
    const auto plan = conversion_service_->BuildQuantizationPlan(
        ModelConversionService::QuantizationRequest{
            .job_id = job_id,
            .source_path = source_path,
            .quantization = normalized_quantizations.front(),
            .staging_directory = staging_directory,
            .retained_output_path = retained_output_path,
            .replace_existing = replace_existing,
        });
    ModelLibraryDownloadJob job;
    job.id = job_id;
    job.job_kind = "quantization";
    job.model_id = BuildQuantizedDisplayName(entry_it->name, normalized_quantizations.front());
    job.node_name = source_node_summary.has_value() ? source_node_summary->node_name
                                                    : target_node_name;
    job.target_root = NormalizePathString(source_path.parent_path());
    job.target_subdir = "";
    job.detected_source_format = "gguf";
    job.desired_output_format = "gguf";
    job.source_urls = {normalized_source_path};
    job.target_paths = {NormalizePathString(plan.retained_output_path)};
    job.quantizations = {normalized_quantizations.front()};
    job.retained_output_paths = {NormalizePathString(plan.retained_output_path)};
    job.current_item = source_path.filename().string();
    job.staging_directory = NormalizePathString(plan.staging_directory);
    job.bytes_total = FileSizeIfExists(source_path);
    job.bytes_done = 0;
    job.part_count = 1;
    job.keep_base_gguf = true;
    job.created_at = support_.utc_now_sql_timestamp();
    job.updated_at = job.created_at;
    if (auto refusal = StoreNewJob(store, job)) {
      return *refusal;
    }
    PersistDownloadJobMetadata(job);
    StartDownloadJob(db_path, job_id);
    return ServiceResult{
        ServiceOutcome::Accepted,
        json{{"status", "accepted"}, {"job", BuildJobPayload(job)}}};
  } catch (const std::exception& error) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"}, {"message", error.what()}}};
  }
}

ServiceResult ModelLibraryService::StopDownloadJob(
    const std::string& db_path,
    const std::optional<std::string>& job_id) const {
  if (!job_id.has_value()) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"}, {"message", "job_id is required"}}};
  }
  const auto job = LoadDownloadJob(db_path, *job_id);
  if (!job.has_value()) {
    return ServiceResult{
        ServiceOutcome::NotFound,
        json{{"status", "not_found"}, {"message", "download job not found"}}};
  }
  if (!ModelLibraryJobKind::MakesFiles(*job)) {
    return RefuseJobAction(*job, "stopped");
  }
  if (job->status == "completed" || job->status == "failed") {
    return ServiceResult{
        ServiceOutcome::Conflict,
        json{{"status", "conflict"},
             {"message", "only queued or running downloads can be stopped"},
             {"job", BuildJobPayload(*job)}}};
  }
  if (job->status == "stopped" || job->status == "stopping") {
    return ServiceResult{
        ServiceOutcome::Ok,
        json{{"status", "ok"}, {"job", BuildJobPayload(*job)}}};
  }
  if (job->status == "queued") {
    UpdateJob(
        db_path,
        *job_id,
        [](ModelLibraryDownloadJob& current) {
          current.status = "stopped";
          current.phase = "stopped";
          current.current_item.clear();
          current.error_message.clear();
        });
    const auto stopped = LoadDownloadJob(db_path, *job_id);
    return ServiceResult{
        ServiceOutcome::Ok,
        json{{"status", "stopped"},
             {"job", stopped.has_value() ? BuildJobPayload(*stopped)
                                          : json{{"id", *job_id}}}}};
  }
  RequestStop(*job_id);
  UpdateJob(
      db_path,
      *job_id,
      [](ModelLibraryDownloadJob& current) {
        current.status = "stopping";
        current.phase = current.phase.empty() ? "stopping" : current.phase;
      });
  const auto stopping = LoadDownloadJob(db_path, *job_id);
  return ServiceResult{
      ServiceOutcome::Accepted,
      json{{"status", "stopping"},
           {"job", stopping.has_value() ? BuildJobPayload(*stopping)
                                        : json{{"id", *job_id}}}}};
}

ServiceResult ModelLibraryService::ResumeDownloadJob(
    const std::string& db_path,
    const std::optional<std::string>& job_id) const {
  if (!job_id.has_value()) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"}, {"message", "job_id is required"}}};
  }
  const auto job = LoadDownloadJob(db_path, *job_id);
  if (!job.has_value()) {
    return ServiceResult{
        ServiceOutcome::NotFound,
        json{{"status", "not_found"}, {"message", "download job not found"}}};
  }
  if (!ModelLibraryJobKind::MakesFiles(*job)) {
    return RefuseJobAction(*job, "resumed");
  }
  if (job->status == "running" || job->status == "stopping") {
    return ServiceResult{
        ServiceOutcome::Conflict,
        json{{"status", "conflict"},
             {"message", "running downloads cannot be resumed"},
             {"job", BuildJobPayload(*job)}}};
  }
  if (job->status == "completed") {
    return ServiceResult{
        ServiceOutcome::Conflict,
        json{{"status", "conflict"},
             {"message", "completed downloads cannot be resumed"},
             {"job", BuildJobPayload(*job)}}};
  }

  {
    naim::ControllerStore store(db_path);
    store.Initialize();
    std::lock_guard<std::mutex> lock(state_->paths_mutex);
    SettleRemoteDeletions(store);
    if (auto refusal = RefuseDuringDeletion(store, *job)) {
      return *refusal;
    }
    ClearStopRequest(*job_id);
    UpdateJob(
        db_path,
        *job_id,
        [](ModelLibraryDownloadJob& current) {
          current.status = "queued";
          current.phase = "queued";
          current.current_item.clear();
          current.error_message.clear();
          current.bytes_done = ExistingDownloadBytesForJob(current);
        });
  }
  const auto resumed = LoadDownloadJob(db_path, *job_id);
  if (resumed.has_value() && !resumed->node_name.empty()) {
    EnqueueRemoteDownloadAssignment(db_path, *resumed);
  } else {
    StartDownloadJob(db_path, *job_id);
  }
  return ServiceResult{
      ServiceOutcome::Accepted,
      json{{"status", "accepted"},
           {"job", resumed.has_value() ? BuildJobPayload(*resumed)
                                       : json{{"id", *job_id}}}}};
}

void ModelLibraryService::EnqueueRemoteDownloadAssignment(
    const std::string& db_path,
    const ModelLibraryDownloadJob& job) const {
  if (job.node_name.empty()) {
    throw std::runtime_error("remote model download assignment requires node_name");
  }
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::HostAssignment assignment;
  assignment.node_name = job.node_name;
  assignment.plane_name = "model-library:" + job.id;
  assignment.desired_generation = 0;
  assignment.max_attempts = 3;
  assignment.assignment_type = "model-library-download";
  json desired_state =
      json{
          {"job_id", job.id},
          {"model_id", job.model_id},
          {"source_urls", job.source_urls},
          {"target_paths", job.target_paths},
          {"target_root", job.target_root},
          {"target_subdir", job.target_subdir},
          {"transport", job.transport},
      };
  if (auto sealed = SealHuggingFaceTokenForDownload(store, job, hugging_face_);
      sealed.has_value()) {
    desired_state["sealed_hugging_face_token"] = *sealed;
  }
  assignment.desired_state_json = desired_state.dump();
  assignment.artifacts_root = job.target_root;
  assignment.status_message = "queued model library download";
  assignment.progress_json =
      json{{"phase", "queued"},
           {"title", "Model download queued"},
           {"detail", "Waiting for storage node to claim the download assignment."},
           {"percent", 0}}
          .dump();
  store.EnqueueHostAssignments(
      {assignment},
      "superseded by a newer model library download assignment");
}

ServiceResult ModelLibraryService::DeleteDownloadJob(
    const std::string& db_path,
    const std::optional<std::string>& job_id) const {
  if (!job_id.has_value()) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"}, {"message", "job_id is required"}}};
  }
  const auto job = LoadDownloadJob(db_path, *job_id);
  if (!job.has_value()) {
    return ServiceResult{
        ServiceOutcome::NotFound,
        json{{"status", "not_found"}, {"message", "download job not found"}}};
  }
  if (!ModelLibraryJobKind::MakesFiles(*job)) {
    if (job->status == "queued" || job->status == "running") {
      return RefuseJobAction(*job, "removed before it is finished");
    }
    // The catalog shows an incomplete model only because of this record.
    const auto entries = ScanEntries(db_path);
    if (std::ranges::any_of(entries, [&](const ModelLibraryEntry& entry) {
          return entry.format == "incomplete" &&
                 ModelLibraryPaths::Overlap(entry.paths, job->target_paths);
        })) {
      return ServiceResult{
          ServiceOutcome::Conflict,
          json{{"status", "conflict"},
               {"message", "Files of this model are left. Delete the model again before you "
                           "remove this record."},
               {"job", BuildJobPayload(*job)}}};
    }
    // Only the record goes. Such a job made no files.
    naim::ControllerStore store(db_path);
    store.DeleteModelLibraryDownloadJob(*job_id);
    return ServiceResult{
        ServiceOutcome::Ok,
        json{{"status", "deleted"},
             {"job_id", *job_id},
             {"deleted_paths", json::array()},
             {"kept_paths", json::array()}}};
  }
  if (job->status == "running" || job->status == "stopping") {
    return ServiceResult{
        ServiceOutcome::Conflict,
        json{{"status", "conflict"},
             {"message", "stop the download before deleting it"},
             {"job", BuildJobPayload(*job)}}};
  }
  if (job->status == "completed") {
    // The files of a completed download are a Model Library item. Delete them
    // through the item, which checks the planes and training jobs that use it.
    return ServiceResult{
        ServiceOutcome::Conflict,
        json{{"status", "conflict"},
             {"message",
              "a completed download can only be hidden; delete its model in the "
              "Model Library"},
             {"job", BuildJobPayload(*job)}}};
  }

  naim::ControllerStore store(db_path);
  store.Initialize();
  // The job delete removes only the partial files of this job. Complete files
  // stay. A path that holds or is in a path of another unfinished job stays,
  // because that job can write to it or resume from it.
  std::vector<std::string> other_job_paths;
  for (const auto& other : store.LoadModelLibraryDownloadJobs()) {
    if (other.id == job->id || other.status == "completed" ||
        !ModelLibraryJobKind::MakesFiles(other)) {
      continue;
    }
    for (const auto& target_path_text : other.target_paths) {
      other_job_paths.push_back(target_path_text + ".part");
    }
    if (!other.staging_directory.empty()) {
      other_job_paths.push_back(other.staging_directory);
    }
  }
  std::vector<std::string> partial_paths;
  for (const auto& target_path_text : job->target_paths) {
    partial_paths.push_back(target_path_text + ".part");
  }
  if (!job->staging_directory.empty()) {
    partial_paths.push_back(job->staging_directory);
  }
  std::vector<std::string> kept_paths;
  std::vector<std::string> job_paths;
  for (const auto& path : partial_paths) {
    const bool shared = std::any_of(
        other_job_paths.begin(), other_job_paths.end(), [&](const std::string& other) {
          return ModelLibraryPaths::Overlap({other}, {path});
        });
    (shared ? kept_paths : job_paths).push_back(path);
  }

  const auto delete_record = [&]() {
    ClearStopRequest(*job_id);
    RemoveDownloadJobMetadata(*job);
    store.DeleteModelLibraryDownloadJob(*job_id);
  };

  if (!job->node_name.empty() && !job_paths.empty() && !ModelLibraryPaths::AnyExists(job_paths)) {
    // The download ran on another node. Only its Hostd can delete the files.
    // The record goes at once: the node deletes only partial files, so the
    // list does not wait for the node. The partial path is the queue key, so
    // this delete does not replace a queued delete of the model itself.
    auto result = QueueRemoteDelete(
        store, job->node_name, job_paths.front(), job_paths, {}, "");
    delete_record();
    result.payload["job_id"] = *job_id;
    result.payload["kept_paths"] = kept_paths;
    return result;
  }

  std::vector<std::string> deleted_paths;
  std::string delete_error_message;
  for (const auto& path : job_paths) {
    if (!RemovePathIfExists(
            std::filesystem::path(path), &deleted_paths, &delete_error_message)) {
      return ServiceResult{
          ServiceOutcome::InternalError,
          json{{"status", "internal_error"},
               {"message", delete_error_message},
               {"job_id", *job_id}}};
    }
  }
  delete_record();
  return ServiceResult{
      ServiceOutcome::Ok,
      json{{"status", "deleted"},
           {"job_id", *job_id},
           {"deleted_paths", deleted_paths},
           {"kept_paths", kept_paths}}};
}

ServiceResult ModelLibraryService::HideDownloadJob(
    const std::string& db_path,
    const std::optional<std::string>& job_id) const {
  if (!job_id.has_value()) {
    return ServiceResult{
        ServiceOutcome::InvalidRequest,
        json{{"status", "bad_request"}, {"message", "job_id is required"}}};
  }
  const auto job = LoadDownloadJob(db_path, *job_id);
  if (!job.has_value()) {
    return ServiceResult{
        ServiceOutcome::NotFound,
        json{{"status", "not_found"}, {"message", "download job not found"}}};
  }
  if (job->status == "running" || job->status == "stopping" ||
      job->status == "queued") {
    return ServiceResult{
        ServiceOutcome::Conflict,
        json{{"status", "conflict"},
             {"message", "only completed, failed, or stopped downloads can be hidden"},
             {"job", BuildJobPayload(*job)}}};
  }

  UpdateJob(
      db_path,
      *job_id,
      [](ModelLibraryDownloadJob& current) {
        current.hidden = true;
      });
  return ServiceResult{
      ServiceOutcome::Ok,
      json{{"status", "hidden"}, {"job_id", *job_id}}};
}

bool ModelLibraryService::EndsWithIgnoreCase(
    const std::string& value,
    const std::string& suffix) {
  if (value.size() < suffix.size()) {
    return false;
  }
  const std::size_t offset = value.size() - suffix.size();
  for (std::size_t index = 0; index < suffix.size(); ++index) {
    if (std::tolower(static_cast<unsigned char>(value[offset + index])) !=
        std::tolower(static_cast<unsigned char>(suffix[index]))) {
      return false;
    }
  }
  return true;
}

bool ModelLibraryService::IsAllDigits(const std::string& value) {
  return !value.empty() &&
         std::all_of(
             value.begin(),
             value.end(),
             [](unsigned char ch) { return std::isdigit(ch) != 0; });
}

std::string ModelLibraryService::Trim(const std::string& value) {
  const auto begin = value.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    return "";
  }
  const auto end = value.find_last_not_of(" \t\r\n");
  return value.substr(begin, end - begin + 1);
}

std::string ModelLibraryService::Lowercase(const std::string& value) {
  std::string result = value;
  std::transform(
      result.begin(),
      result.end(),
      result.begin(),
      [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
      });
  return result;
}

std::string ModelLibraryService::NormalizePathString(
    const std::filesystem::path& path) {
  return ModelLibraryPaths::Normalize(path);
}

bool ModelLibraryService::IsUsableAbsoluteHostPath(const std::string& value) {
  return ModelLibraryPaths::IsUsable(value);
}

std::string ModelLibraryService::FilenameFromUrl(
    const std::string& source_url) {
  std::string trimmed = source_url;
  const auto query_pos = trimmed.find('?');
  if (query_pos != std::string::npos) {
    trimmed = trimmed.substr(0, query_pos);
  }
  const auto fragment_pos = trimmed.find('#');
  if (fragment_pos != std::string::npos) {
    trimmed = trimmed.substr(0, fragment_pos);
  }
  const auto slash_pos = trimmed.find_last_of('/');
  const std::string filename =
      slash_pos == std::string::npos ? trimmed : trimmed.substr(slash_pos + 1);
  if (filename.empty()) {
    throw std::runtime_error(
        "failed to infer filename from URL: " + source_url);
  }
  return filename;
}

std::string ModelLibraryService::TargetFilenameFromUrl(
    const std::string& source_url,
    const std::string& desired_output_format) {
  if (desired_output_format != "tts/qwen3-tts") {
    return FilenameFromUrl(source_url);
  }
  std::string trimmed = source_url;
  const auto query_pos = trimmed.find('?');
  if (query_pos != std::string::npos) {
    trimmed = trimmed.substr(0, query_pos);
  }
  const auto fragment_pos = trimmed.find('#');
  if (fragment_pos != std::string::npos) {
    trimmed = trimmed.substr(0, fragment_pos);
  }
  const auto marker_pos = trimmed.find("/resolve/main/");
  std::string filename =
      marker_pos == std::string::npos
          ? FilenameFromUrl(source_url)
          : trimmed.substr(marker_pos + std::string("/resolve/main/").size());
  std::filesystem::path relative(filename);
  if (relative.empty() || relative.is_absolute()) {
    throw std::runtime_error(
        "failed to infer safe TTS target filename from URL: " + source_url);
  }
  for (const auto& part : relative) {
    if (part == "." || part == "..") {
      throw std::runtime_error(
          "failed to infer safe TTS target filename from URL: " + source_url);
    }
  }
  return relative.generic_string();
}

std::string ModelLibraryService::DetectModelSourceFormat(
    const std::vector<std::string>& source_urls) {
  return ModelConversionService::DetectSourceFormat(source_urls);
}

std::string ModelLibraryService::NormalizeModelOutputFormat(
    const std::string& value) {
  return ModelConversionService::NormalizeOutputFormat(value);
}

std::vector<std::string> ModelLibraryService::NormalizeQuantizationValues(
    const std::vector<std::string>& values) {
  return ModelConversionService::NormalizeQuantizations(values);
}

std::optional<std::uintmax_t> ModelLibraryService::ProbeContentLength(
    const std::string& source_url) const {
  if (!naim::ModelDownloadSourceAllowed(source_url)) return std::nullopt;
  const std::string temp_headers =
      (std::filesystem::temp_directory_path() /
       ("naim-model-head-" +
        std::to_string(naim::platform::CurrentProcessId()) + "-" +
        std::to_string(state_->job_counter.fetch_add(1)) + ".txt"))
          .string();
  std::vector<std::string> arguments{
      "/usr/bin/curl", "--disable", "--globoff", "--proto", "=http,https,file",
      "--proto-redir", "=http,https", "--max-redirs", naim::ModelDownloadRedirectLimit(), "--connect-timeout", "5", "--max-time", "15",
      "-fsSLI", "--output", temp_headers,
  };
  const auto auth_header =
      naim::IsHuggingFaceResolveUrl(source_url)
          ? naim::HuggingFaceAuthHeaderFile::CreateIfTokenAvailable(hugging_face_)
          : nullptr;
  if (auth_header != nullptr) {
    arguments.push_back("-H");
    arguments.push_back("@" + auth_header->path().string());
  }
  arguments.push_back("--");
  arguments.push_back(source_url);
  const int status = RunProcess(arguments);
  std::ifstream input(temp_headers);
  std::filesystem::remove(temp_headers);
  if (status != 0) {
    return std::nullopt;
  }
  std::string line;
  std::optional<std::uintmax_t> last_content_length;
  while (std::getline(input, line)) {
    const std::string trimmed = Trim(line);
    if (trimmed.starts_with("HTTP/")) {
      last_content_length.reset();
    }
    const auto colon = trimmed.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    const std::string key = trimmed.substr(0, colon);
    if (Lowercase(key) != "content-length") {
      continue;
    }
    try {
      last_content_length = static_cast<std::uintmax_t>(
          std::stoull(Trim(trimmed.substr(colon + 1))));
    } catch (...) {
      return std::nullopt;
    }
  }
  return last_content_length;
}

std::optional<std::uintmax_t> ModelLibraryService::FileSizeIfExists(
    const std::filesystem::path& path) {
  std::error_code error;
  if (!std::filesystem::exists(path, error) || error) {
    return std::nullopt;
  }
  if (std::filesystem::is_regular_file(path, error)) {
    const auto size = std::filesystem::file_size(path, error);
    return error ? std::nullopt : std::optional<std::uintmax_t>(size);
  }
  if (!std::filesystem::is_directory(path, error) || error) {
    return std::nullopt;
  }
  std::uintmax_t total = 0;
  for (std::filesystem::recursive_directory_iterator iterator(
           path,
           std::filesystem::directory_options::skip_permission_denied,
           error);
       !error && iterator != std::filesystem::recursive_directory_iterator();
       iterator.increment(error)) {
    if (!iterator->is_regular_file(error) || error) {
      error.clear();
      continue;
    }
    total += iterator->file_size(error);
    if (error) {
      return std::nullopt;
    }
  }
  return error ? std::nullopt : std::optional<std::uintmax_t>(total);
}

bool ModelLibraryService::RemovePathIfExists(
    const std::filesystem::path& path,
    std::vector<std::string>* removed_paths,
    std::string* error_message) {
  std::error_code error;
  if (!std::filesystem::exists(path, error)) {
    return !error;
  }
  if (error) {
    if (error_message != nullptr) {
      *error_message = error.message();
    }
    return false;
  }
  const auto normalized = NormalizePathString(path);
  if (std::filesystem::is_directory(path, error)) {
    std::filesystem::remove_all(path, error);
  } else {
    std::filesystem::remove(path, error);
  }
  if (error) {
    if (error_message != nullptr) {
      *error_message = error.message();
    }
    return false;
  }
  if (removed_paths != nullptr) {
    removed_paths->push_back(normalized);
  }
  return true;
}

bool ModelLibraryService::LooksLikeRecognizedModelDirectory(
    const std::filesystem::path& path) {
  std::error_code error;
  if (!std::filesystem::exists(path, error) || error ||
      !std::filesystem::is_directory(path, error) || error) {
    return false;
  }
  return std::filesystem::exists(path / "config.json", error) ||
         std::filesystem::exists(path / "params.json", error);
}

bool ModelLibraryService::ParseMultipartGgufFilename(
    const std::string& filename,
    std::string* prefix,
    int* part_index,
    int* part_total) {
  if (!EndsWithIgnoreCase(filename, ".gguf")) {
    return false;
  }
  const std::string stem = filename.substr(0, filename.size() - 5);
  const auto of_pos = stem.rfind("-of-");
  if (of_pos == std::string::npos) {
    return false;
  }
  const auto part_sep = stem.rfind('-', of_pos - 1);
  if (part_sep == std::string::npos) {
    return false;
  }
  const std::string part_index_text =
      stem.substr(part_sep + 1, of_pos - (part_sep + 1));
  const std::string part_total_text = stem.substr(of_pos + 4);
  if (!IsAllDigits(part_index_text) || !IsAllDigits(part_total_text)) {
    return false;
  }
  if (prefix != nullptr) {
    *prefix = stem.substr(0, part_sep);
  }
  if (part_index != nullptr) {
    *part_index = std::stoi(part_index_text);
  }
  if (part_total != nullptr) {
    *part_total = std::stoi(part_total_text);
  }
  return true;
}

bool ModelLibraryService::IsVllmFp8ScaleJob(const ModelLibraryDownloadJob& job) {
  if (!ModelLibraryJobKind::IsQuantization(job)) {
    return false;
  }
  if (NormalizeModelOutputFormat(job.desired_output_format) == kVllmFp8ScaleFormat) {
    return true;
  }
  return !job.quantizations.empty() && ModelQuantization::IsVllmFp8Scale(job.quantizations.front());
}

std::string ModelLibraryService::DetectEntryQuantization(const std::string& stem_or_prefix) {
  for (const auto quantization : ModelQuantization::kGguf) {
    const std::string suffix = "-" + std::string(quantization);
    if (stem_or_prefix.size() > suffix.size() &&
        stem_or_prefix.compare(stem_or_prefix.size() - suffix.size(), suffix.size(), suffix) == 0) {
      return std::string(quantization);
    }
  }
  return "base";
}

std::string ModelLibraryService::StripKnownQuantizationSuffix(const std::string& stem) {
  const auto quantization = DetectEntryQuantization(stem);
  if (quantization == "base") {
    return stem;
  }
  const std::string suffix = "-" + quantization;
  return stem.substr(0, stem.size() - suffix.size());
}

std::string ModelLibraryService::BuildQuantizedDisplayName(
    const std::string& raw_name,
    const std::string& quantization) {
  const std::string normalized =
      EndsWithIgnoreCase(raw_name, ".gguf")
          ? raw_name.substr(0, raw_name.size() - 5)
          : raw_name;
  if (quantization == "base") {
    return normalized;
  }
  return StripKnownQuantizationSuffix(normalized) + " - " + quantization;
}

std::vector<std::string> ModelLibraryService::DiscoverRoots(
    const std::string& db_path) const {
  naim::ControllerStore store(db_path);
  const auto desired_states = store.LoadDesiredStates();
  const auto jobs = store.LoadModelLibraryDownloadJobs();
  std::set<std::string> roots;
  for (const auto& host : store.LoadRegisteredHosts()) {
    const auto summary = ModelLibraryNodePlacement::BuildSummary(host);
    if (!AllowsModelLibraryStorageRoot(summary)) {
      continue;
    }
    if (IsUsableAbsoluteHostPath(summary.storage_root)) {
      roots.insert(NormalizePathString(std::filesystem::path(summary.storage_root)));
    }
  }
  for (const auto& configured : library_roots_) {
    const std::string root = Trim(configured);
    if (IsUsableAbsoluteHostPath(root)) {
      roots.insert(NormalizePathString(root));
    }
  }
  for (const auto& desired_state : desired_states) {
    if (!desired_state.bootstrap_model.has_value() ||
        !desired_state.bootstrap_model->local_path.has_value()) {
      continue;
    }
    const std::string& local_path = *desired_state.bootstrap_model->local_path;
    if (!IsUsableAbsoluteHostPath(local_path)) {
      continue;
    }
    std::filesystem::path path(local_path);
    std::error_code error;
    if (std::filesystem::exists(path, error) && !error &&
        std::filesystem::is_regular_file(path, error)) {
      roots.insert(NormalizePathString(path.parent_path()));
      continue;
    }
    if (!error && std::filesystem::exists(path) &&
        std::filesystem::is_directory(path, error) && !error) {
      roots.insert(NormalizePathString(path.parent_path()));
      continue;
    }
    roots.insert(NormalizePathString(path.parent_path()));
  }
  for (const auto& job : jobs) {
    if (!ModelLibraryJobKind::MakesFiles(job)) {
      continue;
    }
    if (IsUsableAbsoluteHostPath(job.target_root)) {
      roots.insert(NormalizePathString(std::filesystem::path(job.target_root)));
    }
    for (const auto& target_path : job.target_paths) {
      if (!IsUsableAbsoluteHostPath(target_path)) {
        continue;
      }
      roots.insert(
          NormalizePathString(std::filesystem::path(target_path).parent_path()));
    }
  }
  return std::vector<std::string>(roots.begin(), roots.end());
}

std::filesystem::path ModelLibraryService::DownloadJobMetadataDirectory(
    const ModelLibraryDownloadJob& job) const {
  if (!IsUsableAbsoluteHostPath(job.target_root)) {
    return {};
  }
  std::filesystem::path directory(job.target_root);
  if (!job.target_subdir.empty()) {
    directory /= job.target_subdir;
  }
  return directory;
}

std::filesystem::path ModelLibraryService::DownloadJobMetadataPath(
    const ModelLibraryDownloadJob& job) const {
  const auto directory = DownloadJobMetadataDirectory(job);
  // Only a job that makes files has a metadata file next to them.
  if (directory.empty() || !ModelLibraryJobKind::MakesFiles(job)) {
    return {};
  }
  return directory /
         (std::string(kJobMetadataPrefix) + job.id + std::string(kJobMetadataSuffix));
}

void ModelLibraryService::PersistDownloadJobMetadata(
    const ModelLibraryDownloadJob& job) const {
  const auto metadata_path = DownloadJobMetadataPath(job);
  if (metadata_path.empty()) {
    return;
  }
  std::error_code error;
  std::filesystem::create_directories(metadata_path.parent_path(), error);
  if (error) {
    return;
  }
  json payload{
      {"id", job.id},
      {"job_kind", ModelLibraryJobKind::Of(job)},
      {"status", job.status},
      {"phase", job.phase},
      {"model_id", job.model_id},
      {"node_name", job.node_name},
      {"target_root", job.target_root},
      {"target_subdir", job.target_subdir},
      {"detected_source_format", job.detected_source_format},
      {"desired_output_format", job.desired_output_format},
      {"source_urls", job.source_urls},
      {"target_paths", job.target_paths},
      {"quantizations", job.quantizations},
      {"retained_output_paths", job.retained_output_paths},
      {"current_item", job.current_item},
      {"staging_directory", job.staging_directory},
      {"bytes_total",
       job.bytes_total.has_value() ? json(*job.bytes_total) : json(nullptr)},
      {"bytes_done", job.bytes_done},
      {"part_count", job.part_count},
      {"keep_base_gguf", job.keep_base_gguf},
      {"transport", job.transport},
      {"error_message", job.error_message},
      {"hidden", job.hidden},
      {"created_at", job.created_at},
      {"updated_at", job.updated_at},
  };
  const auto temp_path = metadata_path.string() + ".tmp";
  {
    std::ofstream out(temp_path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return;
    }
    out << payload.dump(2);
  }
  std::filesystem::rename(temp_path, metadata_path, error);
  if (error) {
    std::filesystem::remove(temp_path, error);
  }
}

void ModelLibraryService::RemoveDownloadJobMetadata(
    const ModelLibraryDownloadJob& job) const {
  const auto metadata_path = DownloadJobMetadataPath(job);
  if (metadata_path.empty()) {
    return;
  }
  std::error_code error;
  std::filesystem::remove(metadata_path, error);
}

void ModelLibraryService::RecoverPersistentJobsFromMetadata(
    const std::string& db_path) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  std::set<std::string> existing_job_ids;
  for (const auto& job : store.LoadModelLibraryDownloadJobs()) {
    existing_job_ids.insert(job.id);
  }
  for (const auto& root_text : DiscoverRoots(db_path)) {
    const std::filesystem::path root(root_text);
    std::error_code error;
    if (!std::filesystem::exists(root, error) || error ||
        !std::filesystem::is_directory(root, error) || error) {
      continue;
    }
    for (std::filesystem::recursive_directory_iterator iterator(
             root,
             std::filesystem::directory_options::skip_permission_denied,
             error);
         !error && iterator != std::filesystem::recursive_directory_iterator();
         iterator.increment(error)) {
      if (error) {
        break;
      }
      if (iterator.depth() > 6) {
        iterator.disable_recursion_pending();
        continue;
      }
      if (!iterator->is_regular_file(error)) {
        error.clear();
        continue;
      }
      error.clear();
      const auto filename = iterator->path().filename().string();
      if (!LooksLikeJobMetadataFilename(filename)) {
        continue;
      }
      std::ifstream input(iterator->path());
      if (!input.is_open()) {
        continue;
      }
      json payload;
      try {
        input >> payload;
      } catch (...) {
        continue;
      }
      if (!payload.is_object() || !payload.contains("id") ||
          !payload.at("id").is_string()) {
        continue;
      }
      ModelLibraryDownloadJob job;
      job.id = payload.value("id", std::string{});
      if (job.id.empty() || existing_job_ids.count(job.id) != 0) {
        continue;
      }
      job.job_kind = payload.value("job_kind", std::string(ModelLibraryJobKind::kDownload));
      if (!ModelLibraryJobKind::MakesFiles(job)) {
        continue;
      }
      job.status = payload.value("status", std::string("queued"));
      job.phase = payload.value("phase", job.status);
      job.model_id = payload.value("model_id", std::string{});
      job.node_name = payload.value("node_name", std::string{});
      job.target_root = payload.value("target_root", std::string{});
      job.target_subdir = payload.value("target_subdir", std::string{});
      job.detected_source_format =
          payload.value("detected_source_format", std::string{});
      job.desired_output_format =
          payload.value("desired_output_format", std::string{});
      if (payload.contains("source_urls") && payload.at("source_urls").is_array()) {
        job.source_urls = payload.at("source_urls").get<std::vector<std::string>>();
      }
      if (payload.contains("target_paths") && payload.at("target_paths").is_array()) {
        job.target_paths = payload.at("target_paths").get<std::vector<std::string>>();
      }
      if (payload.contains("quantizations") && payload.at("quantizations").is_array()) {
        job.quantizations = payload.at("quantizations").get<std::vector<std::string>>();
      }
      if (payload.contains("retained_output_paths") &&
          payload.at("retained_output_paths").is_array()) {
        job.retained_output_paths =
            payload.at("retained_output_paths").get<std::vector<std::string>>();
      }
      job.current_item = payload.value("current_item", std::string{});
      job.staging_directory = payload.value("staging_directory", std::string{});
      if (payload.contains("bytes_total") && !payload.at("bytes_total").is_null()) {
        job.bytes_total = payload.at("bytes_total").get<std::uintmax_t>();
      }
      job.bytes_done = payload.value("bytes_done", std::uintmax_t{0});
      job.part_count = payload.value("part_count", 0);
      job.keep_base_gguf = payload.value("keep_base_gguf", true);
      job.transport = payload.value(
          "transport", std::string(naim::kHuggingFaceXetTransport));
      job.error_message = payload.value("error_message", std::string{});
      job.hidden = payload.value("hidden", false);
      job.created_at = payload.value("created_at", support_.utc_now_sql_timestamp());
      job.updated_at = payload.value("updated_at", job.created_at);

      std::uintmax_t observed_bytes_done = 0;
      bool all_targets_complete = !job.target_paths.empty();
      if (ModelLibraryJobKind::IsQuantization(job) && job.status != "completed") {
        all_targets_complete = false;
      }
      for (const auto& target_path_text : job.target_paths) {
        std::error_code size_error;
        const std::filesystem::path target_path(target_path_text);
        if (std::filesystem::exists(target_path, size_error) && !size_error) {
          observed_bytes_done += std::filesystem::file_size(target_path, size_error);
          all_targets_complete = all_targets_complete && !size_error;
          continue;
        }
        size_error.clear();
        const std::filesystem::path part_path = target_path.string() + ".part";
        if (std::filesystem::exists(part_path, size_error) && !size_error) {
          observed_bytes_done += std::filesystem::file_size(part_path, size_error);
          all_targets_complete = false;
          continue;
        }
        all_targets_complete = false;
      }
      if (observed_bytes_done > 0) {
        job.bytes_done = observed_bytes_done;
      }
      if (job.status == "completed" && !all_targets_complete) {
        job.status = "running";
      }

      store.UpsertModelLibraryDownloadJob(job);
      existing_job_ids.insert(job.id);
    }
  }
}

json ModelLibraryService::BuildJobPayload(
    const ModelLibraryDownloadJob& job) const {
  const bool makes_files = ModelLibraryJobKind::MakesFiles(job);
  const bool active =
      job.status == "queued" || job.status == "running" || job.status == "stopping";
  json payload{
      {"id", job.id},
      {"job_kind", ModelLibraryJobKind::Of(job)},
      {"status", job.status},
      {"phase", job.phase.empty() ? job.status : job.phase},
      {"model_id", job.model_id},
      {"node_name", job.node_name.empty() ? json(nullptr) : json(job.node_name)},
      {"target_root", job.target_root},
      {"target_subdir", job.target_subdir},
      {"detected_source_format",
       job.detected_source_format.empty() ? json(nullptr)
                                          : json(job.detected_source_format)},
      {"desired_output_format",
       job.desired_output_format.empty() ? json(nullptr)
                                         : json(job.desired_output_format)},
      {"source_urls", job.source_urls},
      {"target_paths", job.target_paths},
      {"quantizations", job.quantizations},
      {"keep_base_gguf", job.keep_base_gguf},
      {"transport", job.transport},
      {"staging_directory",
       job.staging_directory.empty() ? json(nullptr) : json(job.staging_directory)},
      {"retained_output_paths", job.retained_output_paths},
      {"current_item", job.current_item},
      {"can_stop", makes_files && (job.status == "queued" || job.status == "running")},
      {"can_resume", makes_files && (job.status == "stopped" || job.status == "failed")},
      {"can_hide",
       !job.hidden &&
           (job.status == "completed" || job.status == "failed" ||
            job.status == "stopped")},
      {"can_delete",
       makes_files ? job.status != "running" && job.status != "stopping" &&
                         job.status != "completed"
                   : !active},
      {"hidden", job.hidden},
      {"bytes_total",
       job.bytes_total.has_value() ? json(*job.bytes_total) : json(nullptr)},
      {"bytes_done", job.bytes_done},
      {"part_count", job.part_count},
      {"error_message",
       job.error_message.empty() ? json(nullptr) : json(job.error_message)},
      {"created_at", job.created_at},
      {"updated_at", job.updated_at},
  };
  if (ModelLibraryJobKind::IsDeletion(job)) {
    ModelDeletionJob::Describe(job, payload);
  }
  return payload;
}

void ModelLibraryService::ResumePersistentJobs(const std::string& db_path) const {
  {
    std::lock_guard<std::mutex> lock(state_->jobs_mutex);
    if (state_->resumed_db_paths.count(db_path) != 0) {
      return;
    }
    state_->resumed_db_paths.insert(db_path);
  }
  RecoverPersistentJobsFromMetadata(db_path);
  naim::ControllerStore store(db_path);
  store.Initialize();
  for (const auto& job : store.LoadModelLibraryDownloadJobs()) {
    if (!job.node_name.empty() || !ModelLibraryJobKind::MakesFiles(job)) {
      continue;
    }
    if (job.status == "queued" || job.status == "running") {
      StartDownloadJob(db_path, job.id);
    }
  }
}

void ModelLibraryService::ReconcileRemoteDownloadStorageFailover(
    const std::string& db_path) const {
  naim::ControllerStore store(db_path);
  store.Initialize();

  std::map<std::string, ModelLibraryNodeSummary> nodes;
  std::vector<ModelLibraryNodeSummary> candidates;
  for (const auto& host : store.LoadRegisteredHosts()) {
    auto summary = ModelLibraryNodePlacement::BuildSummary(host);
    if (summary.node_name.empty()) {
      continue;
    }
    nodes.emplace(summary.node_name, summary);
    if (ModelLibraryNodePlacement::IsAvailableStorageCandidate(summary)) {
      candidates.push_back(std::move(summary));
    }
  }

  for (auto job : store.LoadModelLibraryDownloadJobs()) {
    if (job.node_name.empty() || !ModelLibraryJobKind::IsDownload(job) ||
        (job.status != "queued" && job.status != "running")) {
      continue;
    }
    const auto current = nodes.find(job.node_name);
    if (current != nodes.end() &&
        ModelLibraryNodePlacement::IsAvailableStorageCandidate(current->second)) {
      continue;
    }
    std::optional<std::uintmax_t> required_bytes = job.bytes_total;
    if (!required_bytes.has_value() && !job.source_urls.empty()) {
      std::uintmax_t total = 0;
      bool complete = true;
      for (const auto& source_url : job.source_urls) {
        const auto content_length = ProbeContentLength(source_url);
        if (!content_length.has_value()) {
          complete = false;
          break;
        }
        total += *content_length;
      }
      if (complete) {
        required_bytes = total;
      }
    }
    auto job_candidates = candidates;
    if (required_bytes.has_value()) {
      job_candidates.erase(
          std::remove_if(
              job_candidates.begin(),
              job_candidates.end(),
              [&](const auto& candidate) {
                return candidate.has_storage_capacity &&
                       candidate.storage_free_bytes < *required_bytes;
              }),
          job_candidates.end());
    }
    const auto fallback =
        ModelLibraryNodePlacement::SelectPreferredStorageNode(
            std::move(job_candidates));
    if (!fallback.has_value() || fallback->node_name == job.node_name ||
        !IsUsableAbsoluteHostPath(job.target_root) ||
        !IsUsableAbsoluteHostPath(fallback->storage_root)) {
      continue;
    }

    const std::filesystem::path old_root(job.target_root);
    const std::filesystem::path new_root(fallback->storage_root);
    std::vector<std::string> remapped_paths;
    remapped_paths.reserve(job.target_paths.size());
    bool remappable = !job.target_paths.empty();
    for (const auto& target_path_text : job.target_paths) {
      const std::filesystem::path target_path(target_path_text);
      if (!ModelLibraryNodePlacement::PathBelongsToRoot(target_path, old_root)) {
        remappable = false;
        break;
      }
      const auto relative = target_path.lexically_relative(old_root);
      if (relative.empty() || relative.is_absolute()) {
        remappable = false;
        break;
      }
      remapped_paths.push_back(NormalizePathString(new_root / relative));
    }
    if (!remappable) {
      continue;
    }

    const std::string previous_node = job.node_name;
    job.node_name = fallback->node_name;
    job.target_root = NormalizePathString(new_root);
    job.target_paths = std::move(remapped_paths);
    job.retained_output_paths = job.target_paths;
    job.status = "queued";
    job.phase = "queued";
    job.bytes_done = 0;
    job.error_message.clear();
    job.updated_at = support_.utc_now_sql_timestamp();
    // The next read tries again when the deletion on the new node is finished.
    if (StoreNewJob(store, job)) {
      continue;
    }

    naim::HostAssignment assignment;
    assignment.node_name = job.node_name;
    assignment.plane_name = "model-library:" + job.id;
    assignment.desired_generation = 0;
    assignment.max_attempts = 3;
    assignment.assignment_type = "model-library-download";
    json desired_state =
        json{
            {"job_id", job.id},
            {"model_id", job.model_id},
            {"source_urls", job.source_urls},
            {"target_paths", job.target_paths},
            {"target_root", job.target_root},
            {"target_subdir", job.target_subdir},
            {"storage_failover", true},
            {"previous_node_name", previous_node},
        };
    if (auto sealed = SealHuggingFaceTokenForDownload(store, job, hugging_face_);
        sealed.has_value()) {
      desired_state["sealed_hugging_face_token"] = *sealed;
    }
    assignment.desired_state_json = desired_state.dump();
    assignment.artifacts_root = job.target_root;
    assignment.status_message =
        "queued model library download after storage failover from " + previous_node;
    assignment.progress_json =
        json{{"phase", "queued"},
             {"title", "Model download reassigned"},
             {"detail", "Storage is unavailable; waiting for the fallback node."},
             {"percent", 0},
             {"previous_node_name", previous_node},
             {"node_name", job.node_name}}
            .dump();
    store.SupersedeHostAssignmentsForPlane(
        assignment.plane_name,
        "superseded because storage became unavailable");
    store.EnqueueHostAssignments(
        {assignment},
        "superseded by model library storage failover");
  }
}

std::optional<ModelLibraryService::ModelLibraryDownloadJob>
ModelLibraryService::LoadDownloadJob(
    const std::string& db_path,
    const std::string& job_id) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  return store.LoadModelLibraryDownloadJob(job_id);
}

void ModelLibraryService::UpdateJob(
    const std::string& db_path,
    const std::string& job_id,
    const std::function<void(ModelLibraryDownloadJob&)>& update) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  auto job = store.LoadModelLibraryDownloadJob(job_id);
  if (!job.has_value()) {
    return;
  }
  update(*job);
  job->updated_at = support_.utc_now_sql_timestamp();
  store.UpsertModelLibraryDownloadJob(*job);
  PersistDownloadJobMetadata(*job);
}

bool ModelLibraryService::IsStopRequested(const std::string& job_id) const {
  std::lock_guard<std::mutex> lock(state_->jobs_mutex);
  return state_->stop_requested_job_ids.count(job_id) != 0;
}

void ModelLibraryService::ClearStopRequest(const std::string& job_id) const {
  std::lock_guard<std::mutex> lock(state_->jobs_mutex);
  state_->stop_requested_job_ids.erase(job_id);
}

void ModelLibraryService::RequestStop(const std::string& job_id) const {
  std::lock_guard<std::mutex> lock(state_->jobs_mutex);
  state_->stop_requested_job_ids.insert(job_id);
#if !defined(_WIN32)
  if (const auto it = state_->active_job_pids.find(job_id);
      it != state_->active_job_pids.end() && it->second > 0) {
    kill(static_cast<pid_t>(it->second), SIGTERM);
  }
#endif
}

void ModelLibraryService::RegisterActiveJobProcess(
    const std::string& job_id,
    int pid) const {
  std::lock_guard<std::mutex> lock(state_->jobs_mutex);
  state_->active_job_pids[job_id] = pid;
}

void ModelLibraryService::ClearActiveJobProcess(
    const std::string& job_id) const {
  std::lock_guard<std::mutex> lock(state_->jobs_mutex);
  state_->active_job_pids.erase(job_id);
}

std::vector<ModelLibraryService::ModelLibraryEntry>
ModelLibraryService::ScanEntries(const std::string& db_path) const {
  const auto roots = DiscoverRoots(db_path);
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto reference_map = ModelUsage(store).PlanesByPath();
  PendingDownloadState pending_downloads;
  for (const auto& job : store.LoadModelLibraryDownloadJobs()) {
    if (!ModelLibraryJobKind::MakesFiles(job) || IsDownloadJobComplete(job)) {
      continue;
    }
    for (const auto& target_path_text : job.target_paths) {
      if (!IsUsableAbsoluteHostPath(target_path_text)) {
        continue;
      }
      const std::filesystem::path target_path(target_path_text);
      const auto normalized_target = NormalizePathString(target_path);
      pending_downloads.target_paths.insert(normalized_target);
      std::string multipart_prefix;
      int part_index = 0;
      int part_total = 0;
      if (ParseMultipartGgufFilename(
              target_path.filename().string(),
              &multipart_prefix,
              &part_index,
              &part_total)) {
        pending_downloads.multipart_group_keys.insert(
            NormalizePathString(target_path.parent_path() / multipart_prefix));
      }
    }
  }
  std::map<std::string, ModelLibraryEntry> entries_by_path;
  std::map<std::string, MultipartGroup> multipart_groups;

  for (const auto& root_text : roots) {
    const std::filesystem::path root(root_text);
    std::error_code error;
    if (!std::filesystem::exists(root, error) || error ||
        !std::filesystem::is_directory(root, error) || error) {
      continue;
    }
    for (std::filesystem::recursive_directory_iterator iterator(
             root,
             std::filesystem::directory_options::skip_permission_denied,
             error);
         !error && iterator != std::filesystem::recursive_directory_iterator();
         iterator.increment(error)) {
      if (error) {
        break;
      }
      const auto depth = iterator.depth();
      if (depth > 4) {
        iterator.disable_recursion_pending();
        continue;
      }
      const std::filesystem::path current_path = iterator->path();
      const std::string current_name = current_path.filename().string();
      if (!current_name.empty() && current_name.front() == '.') {
        if (iterator->is_directory(error)) {
          iterator.disable_recursion_pending();
        }
        error.clear();
        continue;
      }
      if (iterator->is_directory(error)) {
        error.clear();
        if (!LooksLikeRecognizedModelDirectory(current_path)) {
          continue;
        }
        iterator.disable_recursion_pending();
        ModelLibraryEntry entry;
        entry.path = NormalizePathString(current_path);
        entry.name = current_path.filename().string();
        entry.kind = "directory";
        entry.format = "model-directory";
        entry.root = root_text;
        entry.paths = {entry.path};
        entry.size_bytes = FileSizeIfExists(current_path).value_or(0);
        const auto reference_it = reference_map.find(entry.path);
        if (reference_it != reference_map.end()) {
          entry.referenced_by = reference_it->second;
          entry.deletable = false;
        }
        entries_by_path[entry.path] = std::move(entry);
        continue;
      }
      if (!iterator->is_regular_file(error)) {
        error.clear();
        continue;
      }
      error.clear();
      const bool current_is_whisper_cpp =
          EndsWithIgnoreCase(current_name, ".bin") &&
          (Lowercase(current_name).rfind("ggml-", 0) == 0 ||
           Lowercase(current_name).find("whisper") != std::string::npos);
      if (!EndsWithIgnoreCase(current_name, ".gguf") && !current_is_whisper_cpp) {
        continue;
      }
      const auto normalized_file_path = NormalizePathString(current_path);
      if (pending_downloads.target_paths.count(normalized_file_path) != 0) {
        continue;
      }
      if (current_is_whisper_cpp) {
        ModelLibraryEntry entry;
        entry.path = normalized_file_path;
        entry.name = current_name;
        entry.kind = "file";
        entry.format = "whisper.cpp";
        entry.quantization = "base";
        entry.root = root_text;
        entry.paths = {entry.path};
        entry.size_bytes = iterator->file_size(error);
        const auto reference_it = reference_map.find(entry.path);
        if (reference_it != reference_map.end()) {
          entry.referenced_by = reference_it->second;
          entry.deletable = false;
        }
        entries_by_path[entry.path] = std::move(entry);
        continue;
      }
      std::string multipart_prefix;
      int part_index = 0;
      int part_total = 0;
      if (ParseMultipartGgufFilename(
              current_name, &multipart_prefix, &part_index, &part_total)) {
        const std::string group_key =
            NormalizePathString(current_path.parent_path() / multipart_prefix);
        auto& group = multipart_groups[group_key];
        group.root = root_text;
        group.name = multipart_prefix;
        group.part_total = std::max(group.part_total, part_total);
        group.paths.push_back(NormalizePathString(current_path));
        group.size_bytes += iterator->file_size(error);
        continue;
      }
      ModelLibraryEntry entry;
      entry.path = NormalizePathString(current_path);
      entry.name = current_name;
      entry.kind = "file";
      entry.format = "gguf";
      entry.quantization = DetectEntryQuantization(current_path.stem().string());
      if (entry.quantization != "base") {
        const auto base_path =
            current_path.parent_path() /
            (StripKnownQuantizationSuffix(current_path.stem().string()) + ".gguf");
        std::error_code base_error;
        if (std::filesystem::exists(base_path, base_error) && !base_error) {
          entry.quantized_from_path = NormalizePathString(base_path);
        }
      }
      entry.root = root_text;
      entry.paths = {entry.path};
      entry.size_bytes = iterator->file_size(error);
      const auto reference_it = reference_map.find(entry.path);
      if (reference_it != reference_map.end()) {
        entry.referenced_by = reference_it->second;
        entry.deletable = false;
      }
      entries_by_path[entry.path] = std::move(entry);
    }
  }

  for (const auto& job : store.LoadModelLibraryDownloadJobs()) {
    if (!ModelLibraryJobKind::MakesFiles(job) || job.status != "completed" ||
        job.node_name.empty()) {
      continue;
    }
    const auto job_paths =
        job.retained_output_paths.empty() ? job.target_paths : job.retained_output_paths;
    if (job_paths.empty()) {
      continue;
    }
    std::vector<std::string> normalized_paths;
    normalized_paths.reserve(job_paths.size());
    for (const auto& path_text : job_paths) {
      if (!IsUsableAbsoluteHostPath(path_text)) {
        continue;
      }
      normalized_paths.push_back(NormalizePathString(std::filesystem::path(path_text)));
    }
    if (normalized_paths.empty()) {
      continue;
    }
    std::sort(normalized_paths.begin(), normalized_paths.end());
    normalized_paths.erase(
        std::unique(normalized_paths.begin(), normalized_paths.end()),
        normalized_paths.end());

    const std::filesystem::path first_path(normalized_paths.front());
    const std::string root =
        IsUsableAbsoluteHostPath(job.target_root)
            ? NormalizePathString(std::filesystem::path(job.target_root))
            : NormalizePathString(first_path.parent_path());
    const auto size_bytes =
        job.bytes_total.has_value()
            ? static_cast<std::uintmax_t>(*job.bytes_total)
            : static_cast<std::uintmax_t>(job.bytes_done);

    if (job.desired_output_format == "model-directory" &&
        IsUsableAbsoluteHostPath(job.target_root) &&
        !job.target_subdir.empty()) {
      const std::string model_directory = NormalizePathString(
          std::filesystem::path(job.target_root) / job.target_subdir);
      if (entries_by_path.count(model_directory) != 0) {
        continue;
      }
      ModelLibraryEntry entry;
      entry.path = model_directory;
      entry.name = std::filesystem::path(model_directory).filename().string();
      entry.kind = "directory";
      entry.format = "model-directory";
      entry.root = root;
      entry.paths = {model_directory};
      entry.size_bytes = size_bytes;
      bool referenced = false;
      for (const auto& path : normalized_paths) {
        const auto reference_it = reference_map.find(path);
        if (reference_it == reference_map.end()) {
          continue;
        }
        referenced = true;
        entry.referenced_by.insert(
            entry.referenced_by.end(),
            reference_it->second.begin(),
            reference_it->second.end());
      }
      if (const auto reference_it = reference_map.find(model_directory);
          reference_it != reference_map.end()) {
        referenced = true;
        entry.referenced_by.insert(
            entry.referenced_by.end(),
            reference_it->second.begin(),
            reference_it->second.end());
      }
      if (referenced) {
        std::sort(entry.referenced_by.begin(), entry.referenced_by.end());
        entry.referenced_by.erase(
            std::unique(entry.referenced_by.begin(), entry.referenced_by.end()),
            entry.referenced_by.end());
        entry.deletable = false;
      }
      entries_by_path[model_directory] = std::move(entry);
      continue;
    }

    if (normalized_paths.size() > 1) {
      std::string multipart_prefix;
      int part_index = 0;
      int part_total = 0;
      const bool multipart =
          ParseMultipartGgufFilename(
              first_path.filename().string(),
              &multipart_prefix,
              &part_index,
              &part_total);
      const std::string group_key =
          multipart
              ? NormalizePathString(first_path.parent_path() / multipart_prefix)
              : normalized_paths.front();
      if (entries_by_path.count(group_key) != 0) {
        continue;
      }
      ModelLibraryEntry entry;
      entry.path = normalized_paths.front();
      entry.name = multipart ? multipart_prefix : first_path.filename().string();
      entry.kind = multipart ? "multipart-gguf" : "file";
      entry.format = "gguf";
      entry.root = root;
      entry.paths = normalized_paths;
      entry.size_bytes = size_bytes;
      entry.part_count = static_cast<int>(normalized_paths.size());
      entry.quantization = DetectEntryQuantization(
          multipart ? multipart_prefix : first_path.stem().string());
      bool referenced = false;
      for (const auto& path : normalized_paths) {
        if (const auto reference_it = reference_map.find(path);
            reference_it != reference_map.end()) {
          referenced = true;
          entry.referenced_by.insert(
              entry.referenced_by.end(),
              reference_it->second.begin(),
              reference_it->second.end());
        }
      }
      if (referenced) {
        std::sort(entry.referenced_by.begin(), entry.referenced_by.end());
        entry.referenced_by.erase(
            std::unique(entry.referenced_by.begin(), entry.referenced_by.end()),
            entry.referenced_by.end());
        entry.deletable = false;
      }
      entries_by_path[group_key] = std::move(entry);
      continue;
    }

    const std::string normalized_path = normalized_paths.front();
    if (entries_by_path.count(normalized_path) != 0) {
      continue;
    }
    ModelLibraryEntry entry;
    entry.path = normalized_path;
    entry.name = first_path.filename().string();
    entry.kind = "file";
    entry.format = EndsWithIgnoreCase(entry.name, ".gguf") ? "gguf" : job.desired_output_format;
    if (entry.format.empty()) {
      entry.format = "unknown";
    }
    entry.root = root;
    entry.paths = {normalized_path};
    entry.size_bytes = size_bytes;
    entry.quantization =
        entry.format == "gguf" ? DetectEntryQuantization(first_path.stem().string()) : "base";
    if (entry.quantization != "base") {
      entry.quantized_from_path =
          NormalizePathString(
              first_path.parent_path() /
              (StripKnownQuantizationSuffix(first_path.stem().string()) + ".gguf"));
    }
    if (const auto reference_it = reference_map.find(entry.path);
        reference_it != reference_map.end()) {
      entry.referenced_by = reference_it->second;
      entry.deletable = false;
    }
    entries_by_path[normalized_path] = std::move(entry);
  }

  for (auto& [group_key, group] : multipart_groups) {
    std::sort(group.paths.begin(), group.paths.end());
    group.paths.erase(
        std::unique(group.paths.begin(), group.paths.end()),
        group.paths.end());
    if (group.paths.empty()) {
      continue;
    }
    if (pending_downloads.multipart_group_keys.count(group_key) != 0) {
      continue;
    }
    if (group.part_total > 0 &&
        static_cast<int>(group.paths.size()) < group.part_total) {
      continue;
    }
    ModelLibraryEntry entry;
    entry.path = group.paths.front();
    entry.name = group.name;
    entry.kind = "multipart-gguf";
    entry.format = "gguf";
    entry.quantization = DetectEntryQuantization(group.name);
    entry.root = group.root;
    entry.paths = group.paths;
    entry.size_bytes = group.size_bytes;
    entry.part_count = static_cast<int>(group.paths.size());
    bool referenced = false;
    for (const auto& path : group.paths) {
      const auto reference_it = reference_map.find(path);
      if (reference_it == reference_map.end()) {
        continue;
      }
      referenced = true;
      entry.referenced_by.insert(
          entry.referenced_by.end(),
          reference_it->second.begin(),
          reference_it->second.end());
    }
    if (const auto reference_it = reference_map.find(group_key);
        reference_it != reference_map.end()) {
      referenced = true;
      entry.referenced_by.insert(
          entry.referenced_by.end(),
          reference_it->second.begin(),
          reference_it->second.end());
    }
    if (referenced) {
      std::sort(entry.referenced_by.begin(), entry.referenced_by.end());
      entry.referenced_by.erase(
          std::unique(entry.referenced_by.begin(), entry.referenced_by.end()),
          entry.referenced_by.end());
      entry.deletable = false;
    }
    entries_by_path[group_key] = std::move(entry);
  }

  std::vector<ModelLibraryEntry> entries;
  entries.reserve(entries_by_path.size());
  for (auto& [_, entry] : entries_by_path) {
    entries.push_back(std::move(entry));
  }
  AddIncompleteEntries(store.LoadModelLibraryDownloadJobs(), entries);
  std::sort(
      entries.begin(),
      entries.end(),
      [](const ModelLibraryEntry& left, const ModelLibraryEntry& right) {
        if (left.root != right.root) {
          return left.root < right.root;
        }
        return left.name < right.name;
      });
  return entries;
}

std::string ModelLibraryService::GenerateJobId() const {
  return "mdl-" +
         std::to_string(
             static_cast<unsigned long long>(std::time(nullptr))) +
         "-" +
         std::to_string(static_cast<unsigned long long>(
             state_->job_counter.fetch_add(1)));
}

void ModelLibraryService::DownloadFile(
    const std::string& db_path,
    const std::string& job_id,
    const std::string& source_url,
    const std::filesystem::path& target_path,
    std::uintmax_t aggregate_prefix,
    const std::optional<std::uintmax_t>& aggregate_total,
    const std::string& transport) const {
  std::filesystem::create_directories(target_path.parent_path());
  auto hugging_face_plan =
      transport == naim::kHuggingFaceHttpTransport
          ? std::nullopt
          : naim::BuildHuggingFaceDownloadPlan(source_url, target_path);
  const auto hugging_face_cli =
      hugging_face_plan.has_value() ? naim::FindHuggingFaceCli(hugging_face_) : std::nullopt;
  const bool use_hugging_face =
      hugging_face_plan.has_value() && hugging_face_cli.has_value();
  const auto content_length =
      use_hugging_face ? std::nullopt : ProbeContentLength(source_url);
  const naim::ModelDownloadStaging staging(
      target_path, use_hugging_face ? std::filesystem::path(hugging_face_plan->relative_path)
                                   : std::filesystem::path{});
  if (use_hugging_face) {
    hugging_face_plan->local_directory = staging.Directory();
  }

  // The header file lives until the curl process ends.
  const auto auth_header =
      !use_hugging_face && naim::IsHuggingFaceResolveUrl(source_url)
          ? naim::HuggingFaceAuthHeaderFile::CreateIfTokenAvailable(hugging_face_)
          : nullptr;
  std::vector<std::string> download_arguments =
      use_hugging_face
          ? naim::BuildHuggingFaceCliArguments(
                hugging_face_, *hugging_face_cli, *hugging_face_plan)
          : std::vector<std::string>{
                "/usr/bin/curl", "--disable", "--globoff", "--proto", "=http,https,file",
                "--proto-redir", "=http,https", "--max-redirs", naim::ModelDownloadRedirectLimit(),
                "-fL",
                "--silent",
                "--show-error",
                "--output",
                staging.File().string(),
            };
  if (!use_hugging_face) {
    if (auth_header != nullptr) {
      download_arguments.push_back("-H");
      download_arguments.push_back("@" + auth_header->path().string());
    }
    download_arguments.push_back("--");
    download_arguments.push_back(source_url);
  }
#if defined(_WIN32)
  auto future = std::async(
      std::launch::async,
      [download_arguments]() { return RunProcess(download_arguments); });
  while (future.wait_for(std::chrono::milliseconds(500)) !=
         std::future_status::ready) {
    const auto bytes_done = FileSizeIfExists(staging.File()).value_or(0);
    UpdateJob(
        db_path,
        job_id,
        [&](ModelLibraryDownloadJob& job) {
          job.bytes_done = aggregate_prefix + bytes_done;
          job.bytes_total = aggregate_total;
          job.current_item = target_path.filename().string();
          job.status = "running";
          job.phase = "running";
        });
    if (IsStopRequested(job_id)) {
      throw DownloadStoppedError();
    }
  }
  const int rc = future.get();
  if (rc != 0 || IsStopRequested(job_id)) {
    if (IsStopRequested(job_id)) {
      throw DownloadStoppedError();
    }
    throw std::runtime_error(
        "failed to download model artifact from " + source_url);
  }
#else
  pid_t pid = fork();
  if (pid < 0) {
    throw std::runtime_error("fork failed while starting model download");
  }
  if (pid == 0) {
    std::vector<char*> argv;
    argv.reserve(download_arguments.size() + 1);
    for (const auto& argument : download_arguments) {
      argv.push_back(const_cast<char*>(argument.c_str()));
    }
    argv.push_back(nullptr);
    execv(download_arguments.front().c_str(), argv.data());
    std::perror("execv model download transport");
    _exit(127);
  }
  RegisterActiveJobProcess(job_id, static_cast<int>(pid));
  int wait_status = 0;
  while (true) {
    const pid_t wait_result = waitpid(pid, &wait_status, WNOHANG);
    if (wait_result == pid) {
      break;
    }
    if (wait_result < 0) {
      ClearActiveJobProcess(job_id);
      throw std::runtime_error("waitpid failed while downloading model artifact");
    }
    const auto bytes_done = FileSizeIfExists(staging.File()).value_or(0);
    UpdateJob(
        db_path,
        job_id,
        [&](ModelLibraryDownloadJob& job) {
          job.bytes_done = aggregate_prefix + bytes_done;
          job.bytes_total = aggregate_total;
          job.current_item = target_path.filename().string();
          job.status = "running";
          job.phase = "running";
        });
    if (IsStopRequested(job_id)) {
      kill(pid, SIGTERM);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
  }
  ClearActiveJobProcess(job_id);
  if (IsStopRequested(job_id)) {
    throw DownloadStoppedError();
  }
  if (!WIFEXITED(wait_status) || WEXITSTATUS(wait_status) != 0) {
    throw std::runtime_error(
        "failed to download model artifact from " + source_url);
  }
#endif
  const auto final_size = staging.Publish(content_length);
  UpdateJob(
      db_path,
      job_id,
      [&](ModelLibraryDownloadJob& job) {
        job.bytes_done = aggregate_prefix + final_size;
        job.bytes_total = aggregate_total;
        job.current_item = target_path.filename().string();
        job.phase = "running";
      });
}

void ModelLibraryService::StartDownloadJob(
    const std::string& db_path,
    const std::string& job_id) const {
  {
    std::lock_guard<std::mutex> lock(state_->jobs_mutex);
    if (state_->active_job_ids.count(job_id) != 0) {
      return;
    }
    state_->active_job_ids.insert(job_id);
  }
  std::thread([service = *this, db_path, job_id]() {
    const auto clear_active = [&service, &job_id]() {
      std::lock_guard<std::mutex> lock(service.state_->jobs_mutex);
      service.state_->active_job_ids.erase(job_id);
    };
    try {
      naim::ControllerStore store(db_path);
      store.Initialize();
      auto snapshot = store.LoadModelLibraryDownloadJob(job_id);
      if (!snapshot.has_value() || !ModelLibraryJobKind::MakesFiles(*snapshot)) {
        service.ClearStopRequest(job_id);
        clear_active();
        return;
      }
      if (snapshot->status == "completed" || snapshot->status == "failed" ||
          snapshot->status == "stopped" || snapshot->status == "stopping") {
        service.ClearStopRequest(job_id);
        clear_active();
        return;
      }
      const bool requires_conversion =
          NormalizeModelOutputFormat(snapshot->detected_source_format) == "safetensors" &&
          NormalizeModelOutputFormat(snapshot->desired_output_format) == "gguf";
      const bool is_quantization_job = ModelLibraryJobKind::IsQuantization(*snapshot);
      if (!is_quantization_job &&
          (!naim::ModelDownloadRootAllowed(snapshot->target_root) ||
           !std::all_of(snapshot->source_urls.begin(), snapshot->source_urls.end(),
                        [](const auto& url) { return naim::ModelDownloadSourceAllowed(url); })))
        throw std::runtime_error("Download outside configured model policy.");
      service.UpdateJob(
          db_path,
          job_id,
          [&](ModelLibraryDownloadJob& job) {
            job.status = "running";
            job.phase = "queued";
            job.current_item = "probing";
            job.bytes_done = is_quantization_job ? 0 : ExistingDownloadBytesForJob(job);
          });
      std::optional<std::uintmax_t> aggregate_total = std::uintmax_t{0};
      if (!is_quantization_job) {
        for (std::size_t index = 0; index < snapshot->source_urls.size(); ++index) {
          if (service.IsStopRequested(job_id)) {
            throw DownloadStoppedError();
          }
          const auto& source_url = snapshot->source_urls.at(index);
          if (index < snapshot->target_paths.size() &&
              snapshot->transport != naim::kHuggingFaceHttpTransport &&
              naim::BuildHuggingFaceDownloadPlan(
                  source_url,
                  std::filesystem::path(snapshot->target_paths.at(index)))
                  .has_value() &&
              naim::FindHuggingFaceCli(service.hugging_face_).has_value()) {
            aggregate_total = std::nullopt;
            break;
          }
          const auto content_length = service.ProbeContentLength(source_url);
          if (!content_length.has_value()) {
            aggregate_total = std::nullopt;
            break;
          }
          *aggregate_total += *content_length;
        }
      }
      service.UpdateJob(
          db_path,
          job_id,
          [&](ModelLibraryDownloadJob& job) {
            job.status = "running";
            job.phase = is_quantization_job ? "quantizing" : "running";
            if (IsVllmFp8ScaleJob(job)) {
              job.phase = "calibrating";
            }
            if (!is_quantization_job) {
              job.bytes_total = aggregate_total;
            }
            if (job.current_item == "probing") {
              job.current_item.clear();
            }
          });
      std::uintmax_t aggregate_prefix = 0;
      std::vector<std::filesystem::path> download_targets;
      if (IsVllmFp8ScaleJob(*snapshot)) {
        if (snapshot->target_paths.empty() || snapshot->source_urls.empty()) {
          throw std::runtime_error("vLLM FP8 scale job is missing source_urls or target_paths");
        }
        const std::filesystem::path model_path(snapshot->source_urls.front());
        const std::filesystem::path retained_output_directory =
            snapshot->retained_output_paths.empty()
                ? std::filesystem::path(snapshot->target_paths.front()).parent_path()
                : std::filesystem::path(snapshot->retained_output_paths.front());
        const auto plan = service.conversion_service_->BuildVllmFp8ScalePlan(
            ModelConversionService::VllmFp8ScaleRequest{
                .job_id = snapshot->id,
                .model_path = model_path,
                .staging_directory = snapshot->staging_directory.empty()
                    ? retained_output_directory.parent_path() /
                          (std::string(kJobMetadataPrefix) + snapshot->id + "-staging")
                    : std::filesystem::path(snapshot->staging_directory),
                .retained_output_directory = retained_output_directory,
                .replace_existing = true,
            });
        service.conversion_service_->ExecuteVllmFp8ScaleCalibration(
            ModelConversionService::VllmFp8ScaleRequest{
                .job_id = snapshot->id,
                .model_path = model_path,
                .staging_directory = plan.staging_directory,
                .retained_output_directory = plan.retained_output_directory,
                .replace_existing = true,
            },
            plan,
            ModelConversionService::JobHooks{
                .stop_requested =
                    [&service, &job_id]() { return service.IsStopRequested(job_id); },
                .register_pid =
                    [&service, &job_id](int pid) {
                      service.RegisterActiveJobProcess(job_id, pid);
                    },
                .clear_pid =
                    [&service, &job_id]() { service.ClearActiveJobProcess(job_id); },
                .update_job =
                    [&service, &db_path, &job_id](
                        const std::string& phase,
                        const std::string& current_item,
                        const std::optional<std::uintmax_t>& bytes_total,
                        std::uintmax_t bytes_done) {
                      service.UpdateJob(
                          db_path,
                          job_id,
                          [&](ModelLibraryDownloadJob& job) {
                            job.status = "running";
                            job.phase = phase;
                            job.current_item = current_item;
                            job.bytes_total = bytes_total;
                            job.bytes_done = bytes_done;
                          });
                    },
            });
        aggregate_prefix = FileSizeIfExists(plan.retained_artifact_path).value_or(0);
      } else if (is_quantization_job) {
        if (snapshot->target_paths.empty() || snapshot->quantizations.empty()) {
          throw std::runtime_error("quantization job is missing target_paths or quantizations");
        }
        const std::filesystem::path source_path =
            snapshot->source_urls.empty()
                ? std::filesystem::path(snapshot->target_root) /
                      (StripKnownQuantizationSuffix(
                           std::filesystem::path(snapshot->current_item).stem().string()) +
                       ".gguf")
                : std::filesystem::path(snapshot->source_urls.front());
        const auto plan = service.conversion_service_->BuildQuantizationPlan(
            ModelConversionService::QuantizationRequest{
                .job_id = snapshot->id,
                .source_path = source_path,
                .quantization = snapshot->quantizations.front(),
                .staging_directory = snapshot->staging_directory.empty()
                    ? std::filesystem::path(snapshot->target_root) /
                          (std::string(kJobMetadataPrefix) + snapshot->id + "-staging")
                    : std::filesystem::path(snapshot->staging_directory),
                .retained_output_path = std::filesystem::path(snapshot->target_paths.front()),
                .replace_existing = true,
            });
        service.conversion_service_->ExecuteQuantization(
            ModelConversionService::QuantizationRequest{
                .job_id = snapshot->id,
                .source_path = source_path,
                .quantization = snapshot->quantizations.front(),
                .staging_directory = plan.staging_directory,
                .retained_output_path = plan.retained_output_path,
                .replace_existing = true,
            },
            plan,
            ModelConversionService::JobHooks{
                .stop_requested =
                    [&service, &job_id]() { return service.IsStopRequested(job_id); },
                .register_pid =
                    [&service, &job_id](int pid) {
                      service.RegisterActiveJobProcess(job_id, pid);
                    },
                .clear_pid =
                    [&service, &job_id]() { service.ClearActiveJobProcess(job_id); },
                .update_job =
                    [&service, &db_path, &job_id](
                        const std::string& phase,
                        const std::string& current_item,
                        const std::optional<std::uintmax_t>& bytes_total,
                        std::uintmax_t bytes_done) {
                      service.UpdateJob(
                          db_path,
                          job_id,
                          [&](ModelLibraryDownloadJob& job) {
                            job.status = "running";
                            job.phase = phase;
                            job.current_item = current_item;
                            job.bytes_total = bytes_total;
                            job.bytes_done = bytes_done;
                          });
                    },
            });
        aggregate_prefix = FileSizeIfExists(plan.retained_output_path).value_or(0);
      } else if (requires_conversion) {
        const std::filesystem::path destination_root =
            snapshot->target_subdir.empty()
                ? std::filesystem::path(snapshot->target_root)
                : std::filesystem::path(snapshot->target_root) / snapshot->target_subdir;
        const auto plan = service.conversion_service_->BuildPlan(
            ModelConversionService::Request{
                .job_id = snapshot->id,
                .model_id = snapshot->model_id,
                .destination_root = destination_root,
                .source_urls = snapshot->source_urls,
                .detected_source_format = snapshot->detected_source_format,
                .desired_output_format = snapshot->desired_output_format,
                .quantizations = snapshot->quantizations,
                .keep_base_gguf = snapshot->keep_base_gguf,
                .staging_directory = snapshot->staging_directory.empty()
                    ? destination_root /
                          (std::string(kJobMetadataPrefix) + snapshot->id + "-staging")
                    : std::filesystem::path(snapshot->staging_directory),
            });
        download_targets = plan.downloaded_source_paths;
        for (std::size_t index = 0; index < snapshot->source_urls.size(); ++index) {
          if (service.IsStopRequested(job_id)) {
            throw DownloadStoppedError();
          }
          if (!naim::ModelDownloadWithinRoot(download_targets.at(index), snapshot->target_root)) {
            throw std::runtime_error("Model destination is outside the download root.");
          }
          service.DownloadFile(
              db_path,
              job_id,
              snapshot->source_urls.at(index),
              download_targets.at(index),
              aggregate_prefix,
              aggregate_total,
              snapshot->transport);
          aggregate_prefix += FileSizeIfExists(download_targets.at(index)).value_or(0);
        }
        service.UpdateJob(
            db_path,
            job_id,
            [&](ModelLibraryDownloadJob& job) {
              job.status = "running";
              job.phase = "converting";
              job.bytes_total = std::nullopt;
              job.bytes_done = 0;
            });
        service.conversion_service_->Execute(
            ModelConversionService::Request{
                .job_id = snapshot->id,
                .model_id = snapshot->model_id,
                .destination_root = destination_root,
                .source_urls = snapshot->source_urls,
                .detected_source_format = snapshot->detected_source_format,
                .desired_output_format = snapshot->desired_output_format,
                .quantizations = snapshot->quantizations,
                .keep_base_gguf = snapshot->keep_base_gguf,
                .staging_directory = plan.staging_directory,
            },
            plan,
            ModelConversionService::JobHooks{
                .stop_requested =
                    [&service, &job_id]() { return service.IsStopRequested(job_id); },
                .register_pid =
                    [&service, &job_id](int pid) {
                      service.RegisterActiveJobProcess(job_id, pid);
                    },
                .clear_pid =
                    [&service, &job_id]() { service.ClearActiveJobProcess(job_id); },
                .update_job =
                    [&service, &db_path, &job_id](
                        const std::string& phase,
                        const std::string& current_item,
                        const std::optional<std::uintmax_t>& bytes_total,
                        std::uintmax_t bytes_done) {
                      service.UpdateJob(
                          db_path,
                          job_id,
                          [&](ModelLibraryDownloadJob& job) {
                            job.status = "running";
                            job.phase = phase;
                            job.current_item = current_item;
                            job.bytes_total = bytes_total;
                            job.bytes_done = bytes_done;
                          });
                    },
            });
      } else {
        for (std::size_t index = 0; index < snapshot->source_urls.size();
             ++index) {
          if (service.IsStopRequested(job_id)) {
            throw DownloadStoppedError();
          }
          const std::filesystem::path target_path(snapshot->target_paths.at(index));
          if (!naim::ModelDownloadWithinRoot(target_path, snapshot->target_root)) {
            throw std::runtime_error("Model destination is outside the download root.");
          }
          service.DownloadFile(
              db_path,
              job_id,
              snapshot->source_urls.at(index),
              target_path,
              aggregate_prefix,
              aggregate_total,
              snapshot->transport);
          aggregate_prefix += FileSizeIfExists(target_path).value_or(0);
        }
      }
      service.UpdateJob(
          db_path,
          job_id,
          [&](ModelLibraryDownloadJob& job) {
            job.status = "completed";
            job.phase = "completed";
            job.bytes_done = aggregate_prefix;
            job.bytes_total =
                (requires_conversion || is_quantization_job) ? std::nullopt : aggregate_total;
            job.current_item.clear();
            job.error_message.clear();
          });
      service.ClearStopRequest(job_id);
    } catch (const DownloadStoppedError&) {
      service.UpdateJob(
          db_path,
          job_id,
          [&](ModelLibraryDownloadJob& job) {
            job.status = "stopped";
            if (job.phase.empty() || job.phase == "queued") {
              job.phase = "stopped";
            }
            job.current_item.clear();
            job.error_message.clear();
          });
      service.ClearStopRequest(job_id);
    } catch (const std::exception& error) {
      if (service.IsStopRequested(job_id)) {
        service.UpdateJob(
            db_path,
            job_id,
            [&](ModelLibraryDownloadJob& job) {
              job.status = "stopped";
              if (job.phase.empty() || job.phase == "queued") {
                job.phase = "stopped";
              }
              job.current_item.clear();
              job.error_message.clear();
            });
        service.ClearStopRequest(job_id);
        clear_active();
        return;
      }
      service.UpdateJob(
          db_path,
          job_id,
          [&](ModelLibraryDownloadJob& job) {
            job.status = "failed";
            if (job.phase.empty()) {
              job.phase = "failed";
            }
            job.error_message = error.what();
            job.current_item.clear();
          });
      service.ClearStopRequest(job_id);
    }
    clear_active();
  }).detach();
}

}  // namespace naim::controller

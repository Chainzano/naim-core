#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/control/model/llama_cpp_tool_paths.h"
#include "naim/control/model/model_conversion_service.h"
#include "naim/control/model/model_library_support.h"
#include "naim/state/sqlite_store.h"

class ModelLibraryService {
 public:
  explicit ModelLibraryService(ModelLibrarySupport support,
                               LlamaCppToolPaths conversion_tools = {});

  nlohmann::json BuildPayload(const std::string& db_path) const;
  nlohmann::json BuildJobsPayload(const std::string& db_path) const;
  nlohmann::json BuildHuggingFaceAuthPayload() const;
  naim::controller::ServiceResult SetHuggingFaceAuth(const nlohmann::json& body) const;
  naim::controller::ServiceResult UpdateMetadata(const std::string& db_path,
                                                 const nlohmann::json& body) const;
  // `path` is the absolute host path of the model entry.
  naim::controller::ServiceResult DeleteEntryByPath(
      const std::string& db_path,
      const std::string& path) const;
  naim::controller::ServiceResult EnqueueDownload(
      const std::string& db_path,
      const nlohmann::json& body) const;
  naim::controller::ServiceResult EnqueueQuantization(
      const std::string& db_path,
      const nlohmann::json& body) const;
  // The job operations refuse a missing `job_id` (InvalidRequest).
  naim::controller::ServiceResult StopDownloadJob(
      const std::string& db_path,
      const std::optional<std::string>& job_id) const;
  naim::controller::ServiceResult ResumeDownloadJob(
      const std::string& db_path,
      const std::optional<std::string>& job_id) const;
  naim::controller::ServiceResult HideDownloadJob(
      const std::string& db_path,
      const std::optional<std::string>& job_id) const;
  naim::controller::ServiceResult DeleteDownloadJob(
      const std::string& db_path,
      const std::optional<std::string>& job_id) const;

  // Applies the result of a Hostd "model-library-delete" assignment. When the
  // node removed the files, the download job records of the item are removed,
  // so the catalog no longer shows it. When it failed, the records stay and
  // keep the error.
  static void ApplyRemoteDeleteResult(
      naim::ControllerStore& store,
      const naim::HostAssignment& assignment,
      bool applied,
      const std::string& message);
  // True when the operator stopped the download job. Progress reports from
  // Hostd must not replace this status.
  static bool IsStopRequested(const naim::ModelLibraryDownloadJobRecord& job);

  // Removes leading and trailing spaces, tabs and line ends.
  static std::string Trim(const std::string& value);

 private:
  struct ModelLibraryEntry {
    std::string path;
    std::string name;
    std::string kind;
    std::string format;
    std::string root;
    std::vector<std::string> paths;
    std::uintmax_t size_bytes = 0;
    int part_count = 1;
    std::vector<std::string> referenced_by;
    bool deletable = true;
    std::string quantization = "base";
    std::string quantized_from_path;
  };

  using ModelLibraryDownloadJob = naim::ModelLibraryDownloadJobRecord;

  struct State {
    std::mutex jobs_mutex;
    std::set<std::string> active_job_ids;
    std::set<std::string> stop_requested_job_ids;
    std::map<std::string, int> active_job_pids;
    std::set<std::string> resumed_db_paths;
    std::atomic<std::uint64_t> job_counter{0};
  };

  static bool EndsWithIgnoreCase(
      const std::string& value,
      const std::string& suffix);
  static bool IsAllDigits(const std::string& value);
  static std::string Lowercase(const std::string& value);
  static std::string NormalizePathString(const std::filesystem::path& path);
  static bool IsUsableAbsoluteHostPath(const std::string& value);
  static std::string FilenameFromUrl(const std::string& source_url);
  static std::string TargetFilenameFromUrl(
      const std::string& source_url,
      const std::string& desired_output_format);
  static std::string DetectModelSourceFormat(
      const std::vector<std::string>& source_urls);
  static std::string NormalizeModelOutputFormat(const std::string& value);
  static std::vector<std::string> NormalizeQuantizationValues(
      const std::vector<std::string>& values);
  std::optional<std::uintmax_t> ProbeContentLength(
      const std::string& source_url) const;
  static std::optional<std::uintmax_t> FileSizeIfExists(
      const std::filesystem::path& path);
  static bool RemovePathIfExists(
      const std::filesystem::path& path,
      std::vector<std::string>* removed_paths,
      std::string* error_message);
  static bool LooksLikeRecognizedModelDirectory(
      const std::filesystem::path& path);
  static bool ParseMultipartGgufFilename(
      const std::string& filename,
      std::string* prefix,
      int* part_index,
      int* part_total);
  static std::string NormalizeJobKind(const std::string& value);
  static bool IsQuantizationJob(const ModelLibraryDownloadJob& job);
  static bool IsVllmFp8ScaleQuantization(const std::string& quantization);
  static bool IsVllmFp8ScaleJob(const ModelLibraryDownloadJob& job);
  static std::string DetectEntryQuantization(const std::string& stem_or_prefix);
  static std::string StripKnownQuantizationSuffix(const std::string& stem);
  static std::string BuildQuantizedDisplayName(
      const std::string& raw_name,
      const std::string& quantization);
  std::filesystem::path DownloadJobMetadataDirectory(
      const ModelLibraryDownloadJob& job) const;
  std::filesystem::path DownloadJobMetadataPath(
      const ModelLibraryDownloadJob& job) const;
  void PersistDownloadJobMetadata(const ModelLibraryDownloadJob& job) const;
  void RemoveDownloadJobMetadata(const ModelLibraryDownloadJob& job) const;
  void RecoverPersistentJobsFromMetadata(const std::string& db_path) const;
  std::vector<std::string> DiscoverRoots(const std::string& db_path) const;
  std::map<std::string, std::vector<std::string>> BuildReferenceMap(
      const std::string& db_path) const;
  nlohmann::json BuildJobPayload(const ModelLibraryDownloadJob& job) const;
  void ReconcileRemoteDownloadStorageFailover(const std::string& db_path) const;
  void ResumePersistentJobs(const std::string& db_path) const;
  std::optional<ModelLibraryDownloadJob> LoadDownloadJob(
      const std::string& db_path,
      const std::string& job_id) const;
  void UpdateJob(
      const std::string& db_path,
      const std::string& job_id,
      const std::function<void(ModelLibraryDownloadJob&)>& update) const;
  bool IsStopRequested(const std::string& job_id) const;
  void ClearStopRequest(const std::string& job_id) const;
  void RequestStop(const std::string& job_id) const;
  void RegisterActiveJobProcess(const std::string& job_id, int pid) const;
  void ClearActiveJobProcess(const std::string& job_id) const;
  std::vector<ModelLibraryEntry> ScanEntries(const std::string& db_path) const;
  std::string GenerateJobId() const;
  void DownloadFile(
      const std::string& db_path,
      const std::string& job_id,
      const std::string& source_url,
      const std::filesystem::path& target_path,
      std::uintmax_t aggregate_prefix,
      const std::optional<std::uintmax_t>& aggregate_total,
      const std::string& transport) const;
  void EnqueueRemoteDownloadAssignment(
      const std::string& db_path,
      const ModelLibraryDownloadJob& job) const;
  // Queues the delete of files on another node to the Hostd of that node.
  naim::controller::ServiceResult QueueRemoteDelete(
      naim::ControllerStore& store,
      const std::string& node_name,
      const std::string& item_path,
      const std::vector<std::string>& paths,
      const std::vector<std::string>& job_ids) const;
  void StartDownloadJob(const std::string& db_path, const std::string& job_id) const;

  ModelLibrarySupport support_;
  std::shared_ptr<State> state_;
  std::shared_ptr<ModelConversionService> conversion_service_;
};

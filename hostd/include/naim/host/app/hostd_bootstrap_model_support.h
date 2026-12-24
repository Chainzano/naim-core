#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "naim/host/app/hostd_bootstrap_active_model_support.h"
#include "naim/host/app/hostd_bootstrap_model_artifact_support.h"
#include "naim/host/app/hostd_bootstrap_transfer_support.h"
#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_file_support.h"
#include "naim/host/app/hostd_reporting_support.h"
#include "naim/host/app/hostd_training_artifact_publication.h"
#include "naim/host/backend/hostd_backend.h"
#include "naim/state/models.h"

namespace naim::hostd {

struct StorageUploadOptions {
  bool if_missing = true;
  std::string expected_sha256;
  std::function<bool()> may_continue;
};

struct StorageDownloadGrant {
  std::function<nlohmann::json()> ticket;
  std::function<bool()> may_continue;
};

class HostdBootstrapModelSupport final {
 public:
  HostdBootstrapModelSupport(
      const HostdBootstrapModelArtifactSupport& artifact_support,
      const HostdBootstrapActiveModelSupport& active_model_support,
      const HostdBootstrapTransferSupport& transfer_support,
      const HostdCommandSupport& command_support,
      const HostdFileSupport& file_support,
      const HostdReportingSupport& reporting_support);

  void BootstrapPlaneModelIfNeeded(
      const naim::DesiredState& state,
      const std::string& node_name,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const;

  std::optional<std::string> PreparedModelSeed(
      const DesiredState& state, const std::string& node_name) const;

  // Reuse the ticketed artifact transport for explicit training inputs.
  void AcquireStorageArtifact(const std::string& source_node,
      const std::string& source_path, const std::string& target_path,
      const std::string& sha256, const std::string& node_name,
      HostdBackend* backend, const std::optional<int>& assignment_id,
      const StorageDownloadGrant *grant = nullptr) const;
  bool UploadStorageArtifact(const std::string& source_path, const std::string& target_node,
      const std::string& relative_path, const std::string& node_name,
      HostdBackend* backend, const std::optional<int>& assignment_id,
      const StorageUploadOptions& options = {},
      std::string* failure_reason = nullptr) const;
  void UploadStorageArtifactFiles(
      const std::vector<naim::storage::BatchFile> &files,
      const std::string &target, const std::string &node, HostdBackend *backend,
      const std::optional<int> &assignment,
      const std::filesystem::path &temporary,
      const std::function<bool()> &may_continue,
      const std::function<void(const nlohmann::json &)> &progress) const;
  void AcquireStorageArtifactFiles(
      const std::vector<naim::storage::BatchFile> &files,
      const std::string &source, const std::string &node, HostdBackend *backend,
      const std::optional<int> &assignment,
      const std::function<bool()> &may_continue,
      const StorageDownloadGrant *grant = nullptr) const;
  void VerifyStorageArtifactFiles(
      const std::vector<TrainingStorageFile> &files,
      const std::string &source_node, const std::string &node_name,
      HostdBackend *backend, const std::optional<int> &assignment_id,
      const std::function<bool()> &may_continue) const;

private:
  void PublishAssignmentProgress(
      HostdBackend* backend,
      const std::optional<int>& assignment_id,
      const std::string& phase,
      const std::string& title,
      const std::string& detail,
      int percent,
      const std::string& plane_name,
      const std::string& node_name,
      const std::optional<std::uintmax_t>& bytes_done = std::nullopt,
      const std::optional<std::uintmax_t>& bytes_total = std::nullopt) const;
  bool TryUseReferenceBootstrapModel(
      const naim::DesiredState& state,
      const std::string& node_name,
      const naim::BootstrapModelSpec& bootstrap_model,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const;
  void PruneUnusedSharedBootstrapArtifactsForReference(
      const naim::DesiredState& state,
      const std::string& node_name,
      const std::string& reference_path) const;
  bool TryAcquireControllerRelayedBootstrapModel(
      const naim::DesiredState& state,
      const std::string& node_name,
      const naim::BootstrapModelSpec& bootstrap_model,
      const std::string& target_path,
      bool write_active_model,
      HostdBackend* backend,
      const std::optional<int>& assignment_id,
      const StorageDownloadGrant *grant = nullptr,
      const std::function<std::string(const std::string&)>& input_digest = {}) const;
  bool TryPrepareWorkerBootstrapModel(
      const naim::DesiredState& state,
      const std::string& node_name,
      const naim::BootstrapModelSpec& bootstrap_model,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const;
  bool TryWriteBackPreparedModel(
      const naim::DesiredState& state,
      const std::string& node_name,
      const naim::BootstrapModelSpec& bootstrap_model,
      const std::string& prepared_path,
      const std::optional<std::string>& prepared_sha256,
      const std::optional<std::uintmax_t>& prepared_size,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const;
  bool ShouldSkipRedundantPreparedWriteback(
      const naim::BootstrapModelSpec& bootstrap_model,
      const std::string& target_node) const;
  bool TryUseSharedBootstrapFromOtherNode(
      const naim::DesiredState& state,
      const std::string& node_name,
      const std::vector<HostdBootstrapModelArtifact>& artifacts,
      const std::string& target_path,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const;
  std::optional<std::uintmax_t> ExpectedArtifactSize(
      const HostdBootstrapModelArtifact& artifact) const;
  bool IsArtifactAlreadyPresent(const HostdBootstrapModelArtifact& artifact) const;
  std::optional<std::uintmax_t> ComputeAggregateExpectedSize(
      const std::vector<HostdBootstrapModelArtifact>& artifacts,
      bool& already_present) const;
  void AcquireArtifactsIfNeeded(
      const naim::DesiredState& state,
      const std::string& node_name,
      const std::vector<HostdBootstrapModelArtifact>& artifacts,
      const std::optional<std::uintmax_t>& aggregate_total,
      bool already_present,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const;
  void VerifyBootstrapChecksumIfNeeded(
      const naim::DesiredState& state,
      const std::string& node_name,
      const naim::BootstrapModelSpec& bootstrap_model,
      const std::vector<HostdBootstrapModelArtifact>& artifacts,
      const std::string& target_path,
      bool already_present,
      HostdBackend* backend,
      const std::optional<int>& assignment_id) const;
  static bool HasBootstrapSource(const naim::BootstrapModelSpec& bootstrap_model);

  const HostdBootstrapModelArtifactSupport& artifact_support_;
  const HostdBootstrapActiveModelSupport& active_model_support_;
  const HostdBootstrapTransferSupport& transfer_support_;
  const HostdCommandSupport& command_support_;
  const HostdFileSupport& file_support_;
  const HostdReportingSupport& reporting_support_;
};

}  // namespace naim::hostd

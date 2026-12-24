#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"

namespace naim::hostd {

class HostdBackend {
 public:
  virtual ~HostdBackend() = default;
  virtual std::unique_ptr<HostdBackend> NewPublicationSession() const {
    return {};
  }

  // A worker with a running model download sets `download_allowed` to false.
  virtual std::optional<naim::HostAssignment>
  ClaimNextHostAssignment(const std::string &node_name,
                          bool control_only = false,
                          bool workspace_release_allowed = true,
                          bool download_allowed = true) = 0;
  virtual bool TransitionClaimedHostAssignment(
      int assignment_id,
      naim::HostAssignmentStatus status,
      const std::string& status_message) = 0;
  virtual bool UpdateHostAssignmentProgress(
      int assignment_id,
      const nlohmann::json& progress) = 0;
  virtual bool MayContinueTrainingPublication(int, bool = false) {
    throw std::runtime_error("Training publication requires a control check.");
  }
  virtual bool IsTrainingAssignmentClosed(int) { return false; }
  // Returns false when the operator stopped the model download.
  virtual bool MayContinueModelDownload(int) { return true; }
  // Claims a runtime request while this worker updates `busy_plane`. The
  // requests of this plane or service stay in the queue.
  virtual std::optional<naim::HostAssignment>
  ClaimRuntimeRequest(const std::string &, const std::string &) {
    return std::nullopt;
  }
  virtual nlohmann::json RequestModelArtifactChunk(
      const std::string& requester_node_name,
      const std::string& source_node_name,
      const std::string& source_path,
      std::uintmax_t offset,
      std::uintmax_t max_bytes, int assignment_id) = 0;
  virtual nlohmann::json LoadModelArtifactChunk(
      const std::string& requester_node_name,
      int assignment_id) = 0;
  virtual nlohmann::json RequestModelArtifactManifest(
      const std::string& requester_node_name,
      const std::string& source_node_name,
      const std::vector<std::string>& source_paths, int assignment_id) = 0;
  virtual nlohmann::json LoadModelArtifactManifest(
      const std::string& requester_node_name,
      int assignment_id) = 0;
  // Relative paths resolve against the registered source storage root. The
  // issued ticket returns absolute paths for the existing peer transport.
  virtual nlohmann::json RequestFileTransferTicket(
      const std::string& requester_node_name,
      const std::string& source_node_name,
      const std::vector<std::string>& source_paths, int assignment_id) = 0;
  virtual nlohmann::json ValidateFileTransferTicket(
      const std::string& source_node_name,
      const std::string& ticket_id) = 0;
  virtual nlohmann::json RequestFileUploadTicket(
      const std::string& uploader_node_name,
      const std::string& target_node_name,
      const std::string& target_relative_path,
      const std::string& sha256,
      std::uintmax_t size_bytes,
      bool if_missing, int assignment_id) = 0;
  virtual nlohmann::json ValidateFileUploadTicket(
      const std::string& target_node_name,
      const std::string& ticket_id) = 0;
  virtual std::string RegisteredStorageRoot() const { return {}; }
  // A ticket for one NAIM release image of a peer (peer image transfer).
  // Only a controller session can issue it.
  virtual nlohmann::json RequestImageTransferTicket(
      const std::string& /*requester_node_name*/,
      const std::string& /*source_node_name*/,
      const std::string& /*image*/) {
    return nlohmann::json{{"status", "not_available"},
                          {"message", "Peer image transfer requires a controller session."}};
  }
  virtual nlohmann::json
  RequestFileBatchDownloadTicket(const std::string &node,
                                 const std::string &source,
                                 const std::vector<std::string> &paths, int assignment_id) {
    return RequestFileTransferTicket(node, source, paths, assignment_id);
  }
  virtual nlohmann::json RequestFileBatchTicket(const std::string &,
                                                const std::string &,
                                                const nlohmann::json &, int) {
    throw std::runtime_error(
        "Batch publication requires a controller session.");
  }
  virtual nlohmann::json ExchangeTrainingUpload(
      const std::string&, const nlohmann::json&) {
    throw std::runtime_error("Browser uploads require an outgoing controller session.");
  }
  virtual nlohmann::json ExchangeControllerCheck(const std::string &,
                                                  const nlohmann::json &) {
    throw std::runtime_error("Controller checks require an outgoing controller session.");
  }
  virtual nlohmann::json ExchangeTrainingBudget(const std::string &,
                                                const nlohmann::json &) {
    throw std::runtime_error(
        "GPU leases require an outgoing controller session.");
  }
  virtual void UpsertHostObservation(const naim::HostObservation& observation) = 0;
  virtual void UpsertHostTelemetry(const naim::HostTelemetryFrame& frame) = 0;
  virtual void AppendEvent(const naim::EventRecord& event) = 0;
  virtual void UpsertDiskRuntimeState(const naim::DiskRuntimeState& state) = 0;
  virtual std::optional<naim::DiskRuntimeState> LoadDiskRuntimeState(
      const std::string& disk_name,
      const std::string& node_name) = 0;
};

}  // namespace naim::hostd

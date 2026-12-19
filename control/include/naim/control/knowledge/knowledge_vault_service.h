#pragma once

#include "naim/knowledge/client_sync_access.h"

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/control/knowledge/knowledge_vault_candidates_query.h"
#include "naim/control/knowledge/knowledge_vault_request.h"
#include "naim/http/controller_http_transport.h"
#include "naim/knowledge/knowledge_types.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

struct KnowledgeVaultServiceRecord {
  std::string service_id = "kv_default";
  std::string node_name;
  std::string image;
  std::string endpoint_host = "127.0.0.1";
  int endpoint_port = 18200;
  std::string desired_state_json = "{}";
  std::string status = "stopped";
  std::string status_message;
  std::string schema_version;
  std::string index_epoch;
  naim::knowledge::KnowledgeSequence latest_event_sequence = 0;
  std::string lineage_id;
  std::string head_event_hash;
  int placement_generation = 0;
  std::string updated_at;
};

class KnowledgeVaultService final {
 public:
  nlohmann::json BuildStatus(const std::string& db_path,
                             const std::string& service_id = "kv_default") const;
  nlohmann::json EnsureServiceForDesiredState(
      const std::string& db_path,
      const naim::DesiredState& desired_state,
      const std::string& source_label) const;
  // Stores the final status of a vault when a node ends the assignment
  // "knowledge-vault-apply". A vault of a stopped plane gets no other check. An
  // assignment whose node never answers does not come here: its vault keeps the
  // status "starting".
  // Other assignments change nothing.
  void RecordApplyResult(const std::string& db_path, const naim::HostAssignment& assignment,
                         naim::HostAssignmentStatus result, const std::string& message) const;
  ServiceResult ApplyService(const std::string& db_path, const nlohmann::json& body) const;
  ServiceResult AttachExternalService(
      const std::string& db_path, const nlohmann::json& body) const;
  ServiceResult StopService(const std::string& db_path, const nlohmann::json& body) const;
  ServiceResult ListCandidates(const std::string& db_path,
                               const KnowledgeVaultCandidatesQuery& query) const;
  ServiceResult ElectService(const std::string& db_path, const nlohmann::json& body) const;
  HttpResponse ProxyServiceRequest(
      const std::string& db_path,
      const KnowledgeVaultRequest& request,
      const std::string& upstream_path,
      int timeout_ms = 120000) const;
  HttpResponse ProxyServiceRequest(
      const std::string& db_path, const KnowledgeVaultRequest& request,
      const std::string& upstream_path, int timeout_ms,
      const naim::knowledge::ClientSyncAccessContext& access) const;

  // A request of a controller path that checked the owner of these
  // protected scopes: the runtime shows their private blocks to it. Only
  // this typed parameter sets naim::knowledge::kProtectedScopesHeader.
  HttpResponse ProxyOwnerRequest(
      const std::string& db_path, const KnowledgeVaultRequest& request,
      const std::string& upstream_path, int timeout_ms,
      const std::vector<std::string>& protected_scopes) const;

  HttpResponse ProxyRetrievalRequest(
      const std::string& db_path, const KnowledgeVaultRequest& request,
      const std::string& upstream_path, int timeout_ms,
      const naim::knowledge::KnowledgeRetrievalTrace& trace,
      const std::vector<std::string>& protected_scopes = {}) const;

  // The headers of a runtime request: the content type of `request` and the
  // typed controller contexts.
  static std::map<std::string, std::string> RuntimeHeaders(
      const KnowledgeVaultRequest& request, const std::string& upstream_path,
      const naim::knowledge::ClientSyncAccessContext* access,
      const naim::knowledge::KnowledgeRetrievalTrace* trace,
      const std::vector<std::string>* protected_scopes);

  HttpResponse RecalculationUsageIndexs(
    const std::string& db_path) const;

  HttpResponse CleanUnusageData(
    const std::string& db_path) const;

 private:
  HttpResponse ProxyServiceRequestWithAccess(
      const std::string& db_path, const KnowledgeVaultRequest& request,
      const std::string& upstream_path, int timeout_ms,
      const naim::knowledge::ClientSyncAccessContext* access,
      const naim::knowledge::KnowledgeRetrievalTrace* trace = nullptr,
      const std::vector<std::string>* protected_scopes = nullptr) const;
  HttpResponse MaintainDefaultVault(const std::string& db_path, const std::string& path) const;
  // An answer that the service gives without an answer of the runtime.
  static HttpResponse LocalAnswer(int status_code, const nlohmann::json& payload);
  static HttpResponse ParseHostdProxyResponsePayload(const nlohmann::json& progress);
  static std::string DefaultKnowledgeImage();
  std::string SelectStorageNode(const std::string& db_path, const nlohmann::json& request) const;
  std::string LoadStorageRoot(
      const std::string& db_path,
      const std::string& node_name) const;
  HttpResponse SendDirectRuntime(
      const KnowledgeVaultServiceRecord& record,
      const std::string& method,
      const std::string& upstream_path,
      const std::string& body,
      const std::map<std::string, std::string>& headers, int timeout_ms = 120000) const;
  HttpResponse SendHostdRuntimeProxy(
      const std::string& db_path,
      const KnowledgeVaultServiceRecord& record,
      const std::string& method,
      const std::string& upstream_path,
      const std::string& body,
      const std::map<std::string, std::string>& headers,
      int timeout_ms) const;
  std::vector<nlohmann::json> RefreshCandidates(
      const std::string& db_path,
      const std::string& service_id,
      const std::string& image,
      const std::optional<naim::knowledge::KnowledgeSequence>& checkpoint_sequence =
          std::nullopt) const;
};

}  // namespace naim::controller

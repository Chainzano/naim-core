#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace naim::knowledge {

using KnowledgeSequence = std::int64_t;

// A protected scope holds the private data of one owner: `external_subject:`
// (an external subject) or `owner:` (a request owner, for example the data
// of program skills). A record with a protected scope is visible only to a
// request that names that scope.
bool IsProtectedKnowledgeScope(std::string_view scope_id);

// The scope rule of the Knowledge Vault. Each protected scope of the record
// must be a requested scope or the owner scope; a record whose scopes are all
// protected is then visible. Else an unscoped record or request matches, and
// a scoped request needs one of the record scopes. `owner_scope` counts only
// when it is an `owner:` scope.
bool KnowledgeScopeAllowed(const nlohmann::json& record_scope_ids,
                           const std::vector<std::string>& requested_scope_ids,
                           std::string_view owner_scope = {});

// The controller names the protected scopes that it admitted for a request
// in this header (a JSON array). The runtime takes protected scopes only from
// it; a protected scope in the request body counts only when the header
// names it. Public request headers never reach the runtime.
inline constexpr std::string_view kProtectedScopesHeader = "x-naim-knowledge-protected-scopes";

// The protected scopes that a request body names in `scope_ids`, `scope_id`
// and `owner_scope`.
std::vector<std::string> RequestProtectedScopes(const nlohmann::json& request);

// Every protected scope of the record is one of `admitted`.
bool ProtectedScopesAdmitted(const nlohmann::json& record_scope_ids,
                             const std::vector<std::string>& admitted);

// This context is created after controller admission, never from public trace headers.
struct KnowledgeRetrievalTrace {
  std::string request_id;
  std::string trace_id;
  std::string span_id;
  std::string plane_id;
  std::vector<std::string> scope_ids;
};

struct KnowledgeBlock {
  std::string block_id;
  std::string knowledge_id;
  std::string owner_plane_id;
  std::string version_id;
  std::string type = "note";
  std::string title;
  std::string body;
  std::string text_index_mode = "full";
  nlohmann::json payload = nlohmann::json::object();
  std::string content_hash;
  std::string created_at;
  std::string created_by;
  std::vector<std::string> source_ids;
  std::vector<std::string> scope_ids;
  double confidence = 1.0;
};

struct KnowledgeHead {
  std::string knowledge_id;
  std::string head_block_id;
  std::string version_id;
  std::string updated_at;
  std::string event_id;
  std::string content_hash;

  unsigned long long created_at_utc = 0;
  unsigned long long updated_at_utc = 0;
  unsigned long long expires_at_utc = 0;
  unsigned int size = 0;
  bool prune_flag = false;
  double obsolescence_index = 1.0;
};

struct KnowledgeRelation {
  std::string relation_id;
  std::string from_block_id;
  std::string to_block_id;
  std::string type = "related";
  double confidence = 1.0;
  std::vector<std::string> scope_ids;
  std::string created_at;
  std::string created_by;
};

struct KnowledgeEvent {
  std::string event_id;
  KnowledgeSequence sequence = 0;
  std::string type;
  std::vector<std::string> scope_ids;
  std::vector<std::string> knowledge_ids;
  std::vector<std::string> block_ids;
  nlohmann::json payload = nlohmann::json::object();
  std::string created_at;
  std::string created_by;
};

struct CapsuleManifest {
  std::string capsule_id;
  std::string plane_id;
  int schema_version = 1;
  std::string storage_engine = "rocksdb";
  std::string storage_profile = "naim-knowledge-capsule-v1";
  KnowledgeSequence base_event_seq = 0;
  std::string created_at;
  nlohmann::json included = nlohmann::json::array();
  nlohmann::json policy = nlohmann::json::object();
  nlohmann::json indexes = nlohmann::json::object();
};

struct OverlayProposal {
  std::string overlay_change_id;
  std::string plane_id;
  std::string capsule_id;
  KnowledgeSequence base_event_seq = 0;
  nlohmann::json base_versions = nlohmann::json::object();
  std::string change_type;
  nlohmann::json proposed_blocks = nlohmann::json::array();
  nlohmann::json proposed_relations = nlohmann::json::array();
  double confidence = 1.0;
  std::string rationale;
  std::string created_at;
  std::string created_by;
};

struct ReplicaMergeCheckpoint {
  std::string replica_merge_id;
  std::string plane_id;
  std::string capsule_id;
  KnowledgeSequence base_event_seq = 0;
  KnowledgeSequence overlay_event_seq_from = 0;
  KnowledgeSequence overlay_event_seq_to = 0;
  KnowledgeSequence canonical_event_seq_before = 0;
  KnowledgeSequence canonical_event_seq_after = 0;
  std::string status = "started";
  std::string merge_policy_version = "v0";
  std::string started_at;
  std::string completed_at;
};

struct KnowledgeVaultPlacement {
  std::string service_id = "kv_default";
  std::string node_name;
  std::string storage_root;
  std::string image;
  std::string endpoint;
};

struct KnowledgeVaultStatus {
  std::string service_id = "kv_default";
  std::string status = "stopped";
  std::string storage_node;
  std::string endpoint;
  std::string store_profile;
  std::string schema_version;
  std::string index_epoch;
  KnowledgeSequence latest_event_sequence = 0;
  nlohmann::json checkpoints = nlohmann::json::object();
};

struct ContextRequest {
  std::string plane_id;
  std::string scope_id;
  std::string request_id;
  std::string mode = "normal";
  int token_budget = 12000;
  std::string freshness = "current";
  std::string query;
  bool include_graph = true;
  int max_graph_depth = 1;
};

struct ContextBundle {
  std::string request_id;
  std::vector<nlohmann::json> context;
  std::vector<nlohmann::json> redacted;
  std::vector<std::string> warnings;
};

struct SourceIngestRequest {
  std::string source_kind;
  std::string source_ref;
  std::string content;
  std::string content_hash;
  std::vector<std::string> scope_ids;
  nlohmann::json metadata = nlohmann::json::object();
};

struct SourceIngestResult {
  std::string source_event_id;
  std::string source_block_id;
  std::string status;
  std::string reason;
};

struct ReviewItem {
  std::string review_id;
  std::string overlay_change_id;
  std::string knowledge_id;
  std::string type;
  std::string status = "pending";
  std::string created_at;
  std::string safe_summary;
  std::vector<std::string> affected_scopes;
  nlohmann::json evidence = nlohmann::json::array();
  nlohmann::json conflicts = nlohmann::json::array();
};

struct RepairFinding {
  std::string finding_id;
  std::string severity = "info";
  std::string type;
  std::string shard_id = "kv_default";
  std::string block_id;
  std::string relation_id;
  KnowledgeSequence event_seq = 0;
  std::string repair_action = "none";
  std::string created_at;
};

class KnowledgeJsonCodec final {
 public:
  static nlohmann::json ToJson(const KnowledgeBlock& value);
  static nlohmann::json ToJson(const KnowledgeHead& value);
  static nlohmann::json ToJson(const KnowledgeRelation& value);
  static nlohmann::json ToJson(const KnowledgeEvent& value);
  static nlohmann::json ToJson(const CapsuleManifest& value);
  static nlohmann::json ToJson(const OverlayProposal& value);
  static nlohmann::json ToJson(const ReplicaMergeCheckpoint& value);
  static nlohmann::json ToJson(const KnowledgeVaultPlacement& value);
  static nlohmann::json ToJson(const KnowledgeVaultStatus& value);
  static nlohmann::json ToJson(const ContextRequest& value);
  static nlohmann::json ToJson(const ContextBundle& value);
  static nlohmann::json ToJson(const SourceIngestRequest& value);
  static nlohmann::json ToJson(const SourceIngestResult& value);
  static nlohmann::json ToJson(const ReviewItem& value);
  static nlohmann::json ToJson(const RepairFinding& value);

  static KnowledgeBlock BlockFromJson(const nlohmann::json& value);
  static KnowledgeRelation RelationFromJson(const nlohmann::json& value);
  static OverlayProposal OverlayFromJson(const nlohmann::json& value);
  static ContextRequest ContextRequestFromJson(const nlohmann::json& value);
  static SourceIngestRequest SourceIngestRequestFromJson(const nlohmann::json& value);
  static ReviewItem ReviewItemFromJson(const nlohmann::json& value);
  static RepairFinding RepairFindingFromJson(const nlohmann::json& value);

 private:
  static std::vector<std::string> StringArray(const nlohmann::json& value, const char* key);
};

}  // namespace naim::knowledge

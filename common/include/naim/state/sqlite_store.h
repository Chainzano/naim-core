#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "naim/planning/network_snapshot.h"
#include "naim/planning/scheduling_policy.h"
#include "naim/state/models.h"
#include "naim/state/retention_settings.h"

namespace naim {

class InteractionOwnerRemoval;
class SkillsFactoryRepository;
class StoreTransaction;

enum class HostAssignmentStatus {
  Held,
  Pending,
  Claimed,
  Applied,
  Failed,
  Superseded,
};

enum class HostObservationStatus {
  Idle,
  Applying,
  Applied,
  Failed,
};

enum class NodeAvailability {
  Active,
  Draining,
  Unavailable,
};

enum class RolloutActionStatus {
  Pending,
  Acknowledged,
  ReadyToRetry,
};

struct HostAssignment {
  int id = 0;
  std::string node_name;
  std::string plane_name;
  int desired_generation = 0;
  int attempt_count = 0;
  int max_attempts = 3;
  std::string assignment_type;
  std::string desired_state_json;
  std::string artifacts_root;
  HostAssignmentStatus status = HostAssignmentStatus::Pending;
  std::string status_message;
  std::string progress_json = "{}";
};

struct HostObservation {
  std::string node_name;
  std::string plane_name;
  std::optional<int> applied_generation;
  std::optional<int> last_assignment_id;
  HostObservationStatus status = HostObservationStatus::Idle;
  std::string status_message;
  std::string observed_state_json;
  std::string runtime_status_json;
  std::string instance_runtime_json;
  std::string gpu_telemetry_json;
  std::string disk_telemetry_json;
  std::string network_telemetry_json;
  std::string cpu_telemetry_json;
  std::string heartbeat_at;
  // The roles that the node asks for. Only a report of the node agent has them,
  // not the database.
  std::optional<std::vector<std::string>> roles;
};

struct NodeAvailabilityOverride {
  std::string node_name;
  NodeAvailability availability = NodeAvailability::Active;
  std::string status_message;
  std::string updated_at;
};

struct RolloutActionRecord {
  int id = 0;
  std::string plane_name;
  int desired_generation = 0;
  int step = 0;
  std::string worker_name;
  std::string action;
  std::string target_node_name;
  std::string target_gpu_device;
  std::vector<std::string> victim_worker_names;
  std::string reason;
  RolloutActionStatus status = RolloutActionStatus::Pending;
  std::string status_message;
};

struct DiskRuntimeState {
  std::string disk_name;
  std::string plane_name;
  std::string node_name;
  std::string image_path;
  std::string filesystem_type;
  std::string loop_device;
  std::string mount_point;
  std::string runtime_state;
  std::string attached_at;
  std::string mounted_at;
  std::string last_verified_at;
  std::string status_message;
  std::string updated_at;
};

struct SchedulerPlaneRuntime {
  std::string plane_name;
  std::string active_action;
  std::string active_worker_name;
  std::string phase;
  int action_generation = 0;
  int stable_samples = 0;
  int rollback_attempt_count = 0;
  std::string source_node_name;
  std::string source_gpu_device;
  std::string target_node_name;
  std::string target_gpu_device;
  std::string previous_state_json;
  std::string status_message;
  std::string started_at;
  std::string updated_at;
};

struct SchedulerWorkerRuntime {
  std::string plane_name;
  std::string worker_name;
  std::string last_move_at;
  std::string last_eviction_at;
  std::optional<int> last_verified_generation;
  std::string last_scheduler_phase;
  std::string last_status_message;
  bool manual_intervention_required = false;
  std::string updated_at;
};

struct SchedulerNodeRuntime {
  std::string plane_name;
  std::string node_name;
  std::string last_move_at;
  std::optional<int> last_verified_generation;
  std::string updated_at;
};

struct EventRecord {
  int id = 0;
  std::string plane_name;
  std::string node_name;
  std::string worker_name;
  std::optional<int> assignment_id;
  std::optional<int> rollout_action_id;
  std::string category;
  std::string event_type;
  std::string severity = "info";
  std::string message;
  std::string payload_json = "{}";
  std::string created_at;
};

struct PlaneRecord {
  std::string name;
  std::string shared_disk_name;
  std::string control_root;
  std::string artifacts_root;
  std::string plane_mode = "compute";
  int generation = 0;
  int applied_generation = 0;
  int rebalance_iteration = 0;
  std::string state;
  std::string created_at;
};

struct RegisteredHostRecord {
  std::string node_name;
  std::string advertised_address;
  std::string public_key_base64;
  std::string controller_public_key_fingerprint;
  std::string transport_mode;
  std::string execution_mode = "mixed";
  std::string registration_state;
  std::string onboarding_key_hash;
  std::string onboarding_state;
  std::string derived_role;
  std::string role_reason;
  bool storage_role_enabled = false;
  // The node pool (the campus power plant). Empty: the node is its own pool.
  std::string pool;
  std::string last_inventory_scan_at;
  std::string session_state;
  std::string session_token;
  std::string session_expires_at;
  std::int64_t session_host_sequence = 0;
  std::int64_t session_controller_sequence = 0;
  std::string capabilities_json = "{}";
  std::string status_message;
  std::string last_session_at;
  std::string last_heartbeat_at;
  std::string created_at;
  std::string updated_at;
};

struct HostPeerLinkRecord {
  std::string observer_node_name;
  std::string peer_node_name;
  std::string peer_endpoint;
  std::string local_interface;
  std::string remote_address;
  bool seen_udp = false;
  bool tcp_reachable = false;
  int rtt_ms = 0;
  std::string last_seen_at;
  std::string last_probe_at;
  std::string updated_at;
};

struct FileTransferTicketRecord {
  std::string ticket_id;
  std::string source_node_name;
  std::string requester_node_name;
  std::string source_paths_json = "[]";
  std::string expires_at;
  std::uintmax_t max_chunk_bytes = 0;
  std::string created_at;
  std::string last_validated_at;
  std::string requester_controller_fingerprint;
};

struct FileUploadTicketRecord {
  std::string purpose = "file";
  std::string ticket_id;
  std::string target_node_name;
  std::string uploader_node_name;
  std::string target_relative_path;
  std::string sha256;
  std::uintmax_t size_bytes = 0;
  bool if_missing = true;
  std::string expires_at;
  std::uintmax_t max_chunk_bytes = 0;
  std::string created_at;
  std::string last_validated_at;
};

struct UserRecord {
  int id = 0;
  std::string username;
  std::string role;
  std::string created_at;
  std::string updated_at;
  std::string last_login_at;
  bool disabled = false;
};

struct WebAuthnCredentialRecord {
  int id = 0;
  int user_id = 0;
  std::string credential_id;
  std::string public_key;
  std::uint32_t counter = 0;
  std::string transports_json = "[]";
  std::string created_at;
  std::string updated_at;
  std::string last_used_at;
};

// The controller keeps only the SHA-256 hash of an invite token. An invite
// with a target user adds a passkey to that user (account recovery).
struct RegistrationInviteRecord {
  int id = 0;
  std::string token_hash;
  int created_by_user_id = 0;
  std::string expires_at;
  std::string created_at;
  std::optional<int> used_by_user_id;
  std::string used_at;
  std::string revoked_at;
  int target_user_id = 0;
};

struct UserSshKeyRecord {
  int id = 0;
  int user_id = 0;
  std::string label;
  std::string public_key;
  std::string fingerprint;
  std::string created_at;
  std::string revoked_at;
  std::string last_used_at;
};

enum class UserAccessUpdateResult { kUpdated, kNotFound, kLastAdministrator };

// The controller keeps only the SHA-256 hash of a session token.
struct AuthSessionRecord {
  std::string token_hash;
  int user_id = 0;
  std::string session_kind;
  std::string plane_name;
  std::string expires_at;
  std::string created_at;
  std::string revoked_at;
  std::string last_used_at;
  std::string principal_id;
  // The login link that opened this browser session, or 0.
  int login_link_id = 0;
  // The key that opened a CLI or personal plane session, or 0.
  int ssh_key_id = 0;

  // true: a person signed in, in the browser ("web") or with naim-cli ("cli").
  bool IsPersonal() const { return session_kind == "web" || session_kind == "cli"; }
};

// A link that signs a person in to the account of its creator. The store
// keeps only the SHA-256 hash of the token.
struct LoginLinkRecord {
  int id = 0;
  int user_id = 0;
  std::string token_hash;
  std::string label;
  std::string expires_at;
  int max_uses = 1;
  int use_count = 0;
  std::string created_at;
  std::string last_used_at;
  std::string last_used_ip;
  std::string revoked_at;
};

struct ServiceAccountRecord {
  std::string id;
  std::string name;
  std::string token_hash;
  int owner_user_id = 0;
  std::string plane_name;
  std::string scopes_json = "[]";
  std::string expires_at;
  std::string created_at;
  std::string rotated_at;
  std::string revoked_at;
  std::string last_used_at;
};

struct InstallationGrantRecord {
  std::string id;
  std::string token_hash;
  std::string plan_fingerprint;
  std::string node_public_key_pem;
  std::string node_key_fingerprint;
  std::string account_manifest_json = "[]";
  std::string expires_at;
  int created_by_user_id = 0;
  std::string exchange_id;
  std::string response_envelope_json;
  std::string receipt_hash;
  std::string created_at;
  std::string exchanged_at;
  std::string acknowledged_at;
  std::string revoked_at;
};

struct AuthAuditEventRecord {
  int id = 0;
  std::string event_type;
  std::string outcome;
  int actor_user_id = 0;
  std::string grant_id;
  std::string remote_addr;
  std::string detail_json = "{}";
  std::string created_at;
};

struct SecuredConnectionUserRecord {
  std::string id;
  std::string name;
  std::string public_key;
  std::string fingerprint;
  std::string search_text;
  std::string last_authorized_at;
  std::string created_at;
  std::string updated_at;
  std::string revoked_at;
};

struct SecuredConnectionSessionRecord {
  std::string token_hash;
  std::string user_id;
  std::string plane_name;
  std::string expires_at;
  std::string created_at;
  std::string revoked_at;
  std::string last_used_at;
};

struct SecuredConnectionAuthLogRecord {
  int id = 0;
  std::string plane_name;
  std::string user_id;
  std::string user_name;
  std::string fingerprint;
  std::string event_type;
  std::string outcome;
  std::string remote_addr;
  std::string message;
  std::string created_at;
  std::string payload_json = "{}";
};

struct ModelLibraryDownloadJobRecord {
  std::string id;
  std::string job_kind = "download";
  std::string status = "queued";
  std::string phase = "queued";
  std::string model_id;
  std::string node_name;
  std::string target_root;
  std::string target_subdir;
  std::string detected_source_format;
  std::string desired_output_format;
  std::vector<std::string> source_urls;
  std::vector<std::string> target_paths;
  std::vector<std::string> quantizations;
  std::vector<std::string> retained_output_paths;
  std::string current_item;
  std::string staging_directory;
  std::optional<std::uintmax_t> bytes_total;
  std::uintmax_t bytes_done = 0;
  int part_count = 0;
  bool keep_base_gguf = true;
  std::string error_message;
  bool hidden = false;
  std::string created_at;
  std::string updated_at;
  // Hugging Face transport: "xet" uses the Hugging Face client, "http" uses
  // curl.
  std::string transport = "xet";
};

struct ModelTrainingRunRecord {
  std::string id;
  std::string payload_json;
};

struct ModelTrainingJobRecord {
  std::string id;
  std::string status = "queued";
  std::string phase = "queued";
  std::string method = "sft_lora";
  std::string runner_profile = "hf-trl-sft";
  std::string model_id;
  std::string base_model_path;
  std::string dataset_source;
  std::string dataset_format;
  std::string node_name;
  std::string output_root;
  std::string output_name;
  std::string adapter_artifact_path;
  std::string progress_store_path;
  std::string training_config_json = "{}";
  std::string error_message;
  bool hidden = false;
  std::string created_at;
  std::string updated_at;
};

// The permanent record of a skill. The content of a skill is in its versions.
struct SkillsFactorySkillRecord {
  std::string id;
  std::string name;
  std::string group_path;
  bool internal = false;
  // The approved version that runs. 0: the skill has no approved version.
  int current_version = 0;
  // Not empty: the current version may not run, for example after the
  // revocation of a parent version.
  std::string blocked_reason;
  std::string created_at;
  std::string updated_at;
};

struct SkillVersionRef {
  std::string skill_id;
  int version = 0;
};

struct SkillPackageFileRecord {
  std::string path;
  std::string sha256;
  std::int64_t size = 0;
};

// One version of a skill. Only the review fields change after creation.
struct SkillVersionRecord {
  std::string skill_id;
  int version = 0;
  std::string kind;  // "program" or "instructions"
  std::string usage;
  std::optional<SkillVersionRef> extends;
  std::string entrypoint;
  std::string runtime_json = "{}";
  std::string input_schema_json = "{}";
  std::string output_schema_json = "{}";
  std::vector<std::string> effects;
  // Program only: the ctx groups that the code uses (files, devices, ui,
  // knowledge, http). The controller places a call by them. A version that
  // has no groups (stored before the field) is not admitted.
  std::optional<std::vector<std::string>> ctx_groups;
  std::string limits_json = "{}";
  // Program only: the public GET templates that the code reads
  // ([{method, url, args}]). A read needs a device grant for them.
  std::string egress_json = "[]";
  std::vector<SkillPackageFileRecord> package_files;
  std::string package_sha256;
  std::string tests_json = "{}";
  std::string author_json = "{}";
  std::string review_status;  // draft, approved, rejected or revoked
  std::vector<std::string> review_checks;
  std::string review_reason;
  std::string review_problems_json = "[]";
  std::string created_at;
  std::string reviewed_at;
};

// A package blob: canonical JSON {"files":[{"path","contentBase64"}]}.
struct SkillPackageBlob {
  std::string sha256;
  std::string content;
};

struct SkillsFactoryGroupRecord {
  std::string path;
  std::string created_at;
  std::string updated_at;
};

struct PlaneSkillBindingRecord {
  std::string plane_name;
  std::string skill_id;
  bool enabled = true;
  std::vector<std::string> session_ids;
  std::vector<std::string> naim_links;
  std::string created_at;
  std::string updated_at;
  // The program effects that the plane allows: read, write, network, device.
  std::vector<std::string> allowed_effects{"read"};
};

// One call of a program skill through the plane tool skill_run. The journal
// holds the context operations of the call; the client cannot change it.
struct SkillCallRecord {
  std::string id;
  std::string plane_name;
  // The owner of the request that started the call. A resume must match it.
  std::string owner_kind;
  std::optional<int> owner_user_id;
  // The continued conversation session of that request; empty without one.
  std::string session_id;
  // The Knowledge Vault scope of the call: {"scopeId","selectedKnowledgeIds"}.
  std::string knowledge_json = "{}";
  std::string tool_call_id;
  std::string skill_id;
  int version = 0;
  std::string package_sha256;
  std::string arguments_json = "{}";
  std::string journal_json = "[]";
  std::string pending_json = "null";
  std::string status = "running";  // running, suspended, completed or failed
  std::string result_json = "null";
  int duration_ms = 0;
  // "plane": the plane skill runner runs the program; "device": the client
  // executor runs it and answers naim_skill_exec.
  std::string placement = "plane";
  // The journal that the client executor reported: entries with hashes,
  // not values. journal_json keeps the entries that the ctx route served.
  std::string client_journal_json = "[]";
  // Grows by one with each update; an update of an older copy fails.
  int revision = 0;
  std::string created_at;
  std::string updated_at;
  // Empty on insert: 24 hours after the insert. A completed or failed call
  // expires 30 days after it finished.
  std::string expires_at;
};

// One key of the data that program skills keep in the plane Knowledge Vault.
// A namespace is (plane, owner, root skill). The row counts the key for the
// quota and lets the controller delete expired blocks.
struct SkillDataKeyRecord {
  std::string plane_name;
  std::string owner_key;
  std::string root_skill_id;
  std::string key_sha256;
  std::string block_id;
  std::int64_t bytes = 0;
  // Epoch milliseconds; 0: the key does not expire.
  std::int64_t expires_at = 0;
  std::string updated_at;
};

// A device grant for the declared public reads of one program skill package.
// The outbound broker checks the signature and the URL of each read; the
// controller keeps the grant and sends it with each read of that package.
struct SkillEgressGrantRecord {
  std::string plane_name;
  std::string skill_id;
  std::string package_sha256;
  // sha256 of [issuer device, release nonce]: the release id of the broker.
  std::string grant_id;
  // {"meshApproval": <the signed device envelope>}.
  std::string authorization_json = "{}";
  // The signed egress templates.
  std::string egress_json = "[]";
  std::string issuer_device_id;
  // The principal of the signed release (the user of the device).
  std::string issuer_principal;
  // The controller principal that stored the grant: "user:<id>" or
  // "service:<id>". Only it lists, replaces and revokes the grant.
  std::string owner_principal;
  std::int64_t expires_at_ms = 0;
  std::string created_at;
  // Empty while the grant is active.
  std::string revoked_at;
};

// A skill version that one model does not use: a run of this model broke the
// contract of the version, or the model revoked the version. Other models can
// use it. Only the owner revokes a version for all models.
struct SkillModelBlockRecord {
  // The plane that runs the model. A model of a multi-model plane has its
  // member plane.
  std::string model_plane;
  std::string skill_id;
  int version = 0;
  std::string reason;
  std::string created_at;
};

// A background job in which the model creates a program skill for a plane.
// It is bound to the plane, the owner and the session of the request that
// started it.
struct SkillAuthoringJobRecord {
  std::string id;
  std::string plane_name;
  std::string owner_kind;
  std::optional<int> owner_user_id;
  std::string session_id;
  std::string task;
  // The skill to change (a new version), or empty for a new skill.
  std::string skill_id;
  // {"skillId","version"?} of the parent skill, or null.
  std::string extends_json = "null";
  // queued, running, approved, rejected, failed or cancelled.
  std::string status = "queued";
  int attempts = 0;
  std::string result_json = "{}";
  // The next response of the session has reported the finished job.
  bool notified = false;
  std::string created_at;
  std::string updated_at;
};

struct PlaneSkillCatalogRecord {
  SkillsFactorySkillRecord skill;
  std::optional<SkillVersionRecord> current;
  std::optional<PlaneSkillBindingRecord> binding;
};

struct InteractionSessionRecord {
  std::string session_id;
  std::string plane_name;
  std::string owner_kind = "anonymous";
  std::optional<int> owner_user_id;
  std::string auth_session_kind;
  std::string state = "active";
  std::string last_used_at;
  std::string archived_at;
  std::string archive_path;
  std::string archive_codec;
  std::string archive_sha256;
  std::string context_state_json = "{}";
  int latest_prompt_tokens = 0;
  int estimated_context_tokens = 0;
  std::string compression_state = "none";
  int version = 1;
  std::string created_at;
  std::string updated_at;
};

struct InteractionMessageRecord {
  std::string session_id;
  int seq = 0;
  std::string role;
  std::string kind;
  std::string content_json = "null";
  std::string usage_json = "{}";
  std::string created_at;
};

struct InteractionSummaryRecord {
  int id = 0;
  std::string session_id;
  int turn_range_start = 0;
  int turn_range_end = 0;
  std::string summary_json = "{}";
  std::string created_at;
};

struct InteractionArchiveRecord {
  std::string session_id;
  std::string plane_name;
  std::string owner_kind = "anonymous";
  std::optional<int> owner_user_id;
  std::string archive_path;
  std::string archive_codec;
  std::string archive_sha256;
  std::string archived_at;
  std::string restore_state = "archived";
  std::string created_at;
  std::string updated_at;
};

struct InteractionOwnerDataCounts {
  int sessions = 0;
  int messages = 0;
  int summaries = 0;
  int archives = 0;
};

// The archive paths that the database has for one session.
struct InteractionSessionArchivePaths {
  std::string session_id;
  std::vector<std::string> paths;
};

struct PlaneDelegatedOwnerSurface {
  int id = 0;
  std::string username;
  std::string role;
};

struct PlaneKnowledgeRef {
  std::string service_id;
  std::string schema_version;
  std::string index_epoch;
  std::string lineage_id;
  std::string head_event_hash;
  long long latest_event_sequence = 0;
};

struct PlaneMigrationBundle {
  PlaneRecord plane;
  std::vector<SkillsFactorySkillRecord> skills;
  // The current versions of `skills`. Package blobs are not exported.
  std::vector<SkillVersionRecord> skill_versions;
  std::optional<UserRecord> owner_user;
  // --- Delegation-only additive fields (send-side export, do not change v1/v2 codecs). ---
  // Sanitized full v2 desired state payload (string produced by SerializeDesiredStateV2Json).
  std::string desired_state_v2_json;
  int desired_generation = 0;
  std::vector<PlaneSkillBindingRecord> skill_bindings;
  std::vector<PlaneKnowledgeRef> knowledge_refs;
  // Surface owner identity without secrets (no tokens).
  std::optional<PlaneDelegatedOwnerSurface> owner_surface;

};

using InvitedCredential = std::variant<UserSshKeyRecord, WebAuthnCredentialRecord>;

class ControllerStore {
public:
  explicit ControllerStore(std::string db_path);
  ~ControllerStore();

  ControllerStore(const ControllerStore &) = delete;
  ControllerStore &operator=(const ControllerStore &) = delete;

  void Initialize();
  std::unique_ptr<StoreTransaction> BeginTransaction();
  void ReplaceDesiredState(const DesiredState &state, int generation);
  // With an expected generation, the check and the save are one transaction.
  // Throws PlaneGenerationConflict.
  void ReplaceDesiredState(const DesiredState &state, int generation,
                           int rebalance_iteration,
                           std::optional<int> expected_generation = std::nullopt);
  // A plane that does not exist has the generation 0.
  // Throws PlaneGenerationConflict.
  void RequireGeneration(const std::string &plane_name, int expected) const;
  void ReplaceDesiredState(const DesiredState &state);
  std::optional<DesiredState> LoadDesiredState() const;
  std::optional<DesiredState>
  LoadDesiredState(const std::string &plane_name) const;
  std::vector<DesiredState> LoadDesiredStates() const;
  std::optional<int> LoadDesiredGeneration() const;
  std::optional<int> LoadDesiredGeneration(const std::string &plane_name) const;
  std::optional<int> LoadRebalanceIteration() const;
  std::optional<int>
  LoadRebalanceIteration(const std::string &plane_name) const;
  std::vector<PlaneRecord> LoadPlanes() const;
  std::optional<PlaneRecord> LoadPlane(const std::string &plane_name) const;
  // Deletes the records and the tokens of the plane in one transaction. The
  // audit log gets a record for each deleted service token.
  void DeletePlane(const std::string &plane_name);
  // The controller settings with the service tokens of the plane have the name
  // of the service after this prefix.
  static std::string PlaneServiceTokenPrefix(const std::string &plane_name);
  void UpsertRegisteredHost(const RegisteredHostRecord &host);
  bool ConsumeHostSessionNonce(const std::string &node_name,
                               const std::string &nonce,
                               const std::string &expires_at);
  std::optional<RegisteredHostRecord>
  LoadRegisteredHost(const std::string &node_name) const;
  std::vector<RegisteredHostRecord> LoadRegisteredHosts(
      const std::optional<std::string> &node_name = std::nullopt) const;
  // Sets the pool of a registered node; returns false for an unknown node.
  bool UpdateRegisteredHostPool(const std::string &node_name, const std::string &pool);
  void UpsertHostPeerLink(const HostPeerLinkRecord &link);
  int DeleteStaleHostPeerLinks(const std::string &cutoff_timestamp);
  std::vector<HostPeerLinkRecord> LoadHostPeerLinks(
      const std::optional<std::string> &observer_node_name = std::nullopt,
      const std::optional<std::string> &peer_node_name = std::nullopt) const;
  void SaveNetworkSnapshot(const NetworkSnapshot& snapshot);
  // Keeps only the newest snapshot: atomically replaces stored rows (no
  // history retained).
  void SaveLatestNetworkSnapshot(const NetworkSnapshot& snapshot);
  std::optional<NetworkSnapshot> LoadLatestNetworkSnapshot() const;
  void InsertFileTransferTicket(const FileTransferTicketRecord &ticket);
  std::optional<FileTransferTicketRecord>
  LoadFileTransferTicket(const std::string &ticket_id) const;
  bool MarkFileTransferTicketValidated(const std::string &ticket_id,
                                       const std::string &validated_at);
  void InsertFileUploadTicket(const FileUploadTicketRecord &ticket);
  std::optional<FileUploadTicketRecord>
  LoadFileUploadTicket(const std::string &ticket_id) const;
  bool MarkFileUploadTicketValidated(const std::string &ticket_id,
                                     const std::string &validated_at);
  int LoadUserCount() const;
  std::optional<UserRecord> LoadUserById(int user_id) const;
  std::optional<UserRecord>
  LoadUserByUsername(const std::string &username) const;
  std::vector<UserRecord> LoadUsers() const;
  UserRecord CreateBootstrapAdmin(const std::string &username);
  std::optional<UserRecord> EnrollInvitedCredential(
      const std::string &hash, const std::string &username, int target_id, InvitedCredential credential);
  UserRecord CreateInvitedUser(const std::string &invite_token_hash,
                               const std::string &username);
  void UpdateUserLastLoginAt(int user_id, const std::string &last_login_at);
  bool SetTrainingOperator(int user_id, bool enabled);
  UserAccessUpdateResult UpdateUserAccess(int user_id, const std::string &role,
                                          bool disabled,
                                          const std::string &changed_at);
  void InsertWebAuthnCredential(const WebAuthnCredentialRecord &credential);
  void UpdateWebAuthnCredentialCounter(const std::string &credential_id,
                                       std::uint32_t counter,
                                       const std::string &last_used_at);
  std::vector<WebAuthnCredentialRecord>
  LoadWebAuthnCredentialsForUser(int user_id) const;
  std::optional<WebAuthnCredentialRecord>
  LoadWebAuthnCredentialById(const std::string &credential_id) const;
  bool DeleteWebAuthnCredential(int user_id, int credential_row_id);
  RegistrationInviteRecord
  CreateRegistrationInvite(int created_by_user_id,
                           const std::string &token_hash,
                           const std::string &expires_at,
                           int target_user_id = 0);
  std::optional<RegistrationInviteRecord>
  LoadRegistrationInviteByTokenHash(const std::string &token_hash) const;
  std::vector<RegistrationInviteRecord> LoadActiveRegistrationInvites() const;
  bool RevokeRegistrationInvite(int invite_id, const std::string &revoked_at);
  void InsertUserSshKey(const UserSshKeyRecord &ssh_key);
  std::vector<UserSshKeyRecord> LoadActiveUserSshKeys(int user_id) const;
  std::optional<UserSshKeyRecord>
  LoadActiveUserSshKeyByFingerprint(int user_id,
                                    const std::string &fingerprint) const;
  std::optional<UserSshKeyRecord>
  LoadActiveUserSshKeyById(int ssh_key_id) const;
  bool RevokeUserSshKey(int ssh_key_id, const std::string &revoked_at);
  void TouchUserSshKey(int ssh_key_id, const std::string &last_used_at);
  bool InsertAuthSession(const AuthSessionRecord &session);
  std::optional<AuthSessionRecord> LoadActiveAuthSession(
      const std::string &token_hash,
      const std::optional<std::string> &session_kind = std::nullopt,
      const std::optional<std::string> &plane_name = std::nullopt) const;
  std::vector<AuthSessionRecord> LoadActiveAuthSessionsForUser(int user_id) const;
  bool RevokeAuthSession(const std::string &token_hash,
                         const std::string &revoked_at);
  int RevokeAuthSessionsForUser(int user_id, const std::string &revoked_at);
  // The sessions of naim-cli, which an SSH key opened.
  bool TouchAuthSession(const std::string &token_hash,
                        const std::string &last_used_at);
  LoginLinkRecord InsertLoginLink(const LoginLinkRecord &link);
  // The links of the user that are not revoked and not expired, newest first.
  std::vector<LoginLinkRecord> LoadLoginLinksForUser(int user_id) const;
  std::optional<LoginLinkRecord> LoadLoginLinkById(int link_id) const;
  // Counts one use of an active link that has uses left. Returns the link
  // after the use, or nothing when the link is unknown, revoked, expired or
  // used up.
  std::optional<LoginLinkRecord> UseLoginLink(const std::string &token_hash,
                                              const std::string &used_at,
                                              const std::string &used_ip);
  // Revokes a link of the user and the sessions that the link opened.
  // Returns the number of revoked sessions, or nothing when the user has no
  // such link that is not revoked.
  std::optional<int> RevokeLoginLink(int user_id, int link_id,
                                     const std::string &revoked_at);
  void InsertServiceAccount(const ServiceAccountRecord &account);
  void UpsertServiceAccount(const ServiceAccountRecord &account);
  std::vector<ServiceAccountRecord>
  LoadServiceAccounts(bool include_revoked = false) const;
  std::optional<ServiceAccountRecord>
  LoadActiveServiceAccountByTokenHash(const std::string &token_hash) const;
  std::optional<ServiceAccountRecord>
  LoadServiceAccountById(const std::string &id) const;
  std::optional<ServiceAccountRecord>
  LoadServiceAccountByName(const std::string &name) const;
  bool RotateServiceAccount(const std::string &id,
                            const std::string &token_hash,
                            const std::string &rotated_at);
  bool RevokeServiceAccount(const std::string &id,
                            const std::string &revoked_at);
  bool TouchServiceAccount(const std::string &id,
                           const std::string &last_used_at);
  void InsertInstallationGrant(const InstallationGrantRecord &grant);
  std::optional<InstallationGrantRecord>
  LoadActiveInstallationGrantByTokenHash(const std::string &token_hash) const;
  std::optional<InstallationGrantRecord>
  LoadInstallationGrantById(const std::string &id) const;
  std::vector<InstallationGrantRecord>
  LoadInstallationGrants(bool include_terminal = false) const;
  // Call it in a transaction, and do not commit that when the result is false.
  bool CompleteInstallationGrantExchange(
      const std::string &id, const std::string &exchange_id,
      const std::string &response_envelope_json,
      const std::string &receipt_hash, const std::string &exchanged_at,
      const std::vector<ServiceAccountRecord> &accounts);
  bool AcknowledgeInstallationGrant(const std::string &id,
                                    const std::string &receipt_hash,
                                    const std::string &acknowledged_at);
  bool RevokeInstallationGrant(const std::string &id,
                               const std::string &revoked_at);
  void InsertAuthAuditEvent(const AuthAuditEventRecord &event);
  std::vector<AuthAuditEventRecord> LoadAuthAuditEvents(
      const std::optional<std::string> &grant_id = std::nullopt,
      int limit = 100) const;
  void UpsertSecuredConnectionUser(const SecuredConnectionUserRecord &user);
  std::optional<SecuredConnectionUserRecord>
  LoadActiveSecuredConnectionUser(const std::string &user_id) const;
  std::optional<SecuredConnectionUserRecord>
  LoadActiveSecuredConnectionUserByNameAndFingerprint(
      const std::string &name, const std::string &fingerprint) const;
  std::optional<SecuredConnectionUserRecord>
  LoadActiveSecuredConnectionUserByFingerprint(
      const std::string &fingerprint) const;
  std::vector<SecuredConnectionUserRecord> LoadSecuredConnectionUsers(
      const std::optional<std::string> &search = std::nullopt,
      bool include_revoked = false) const;
  bool RevokeSecuredConnectionUser(const std::string &user_id,
                                   const std::string &revoked_at);
  void TouchSecuredConnectionUser(const std::string &user_id,
                                  const std::string &last_authorized_at);
  void
  InsertSecuredConnectionSession(const SecuredConnectionSessionRecord &session);
  std::optional<SecuredConnectionSessionRecord>
  LoadActiveSecuredConnectionSession(const std::string &token_hash,
                                     const std::string &plane_name) const;
  bool TouchSecuredConnectionSession(const std::string &token_hash,
                                     const std::string &last_used_at);
  void
  InsertSecuredConnectionAuthLog(const SecuredConnectionAuthLogRecord &log);
  std::vector<SecuredConnectionAuthLogRecord> LoadSecuredConnectionAuthLog(
      const std::optional<std::string> &plane_name = std::nullopt,
      const std::optional<std::string> &user_id = std::nullopt,
      int limit = 100) const;
  void UpsertModelLibraryDownloadJob(const ModelLibraryDownloadJobRecord &job);
  std::optional<ModelLibraryDownloadJobRecord>
  LoadModelLibraryDownloadJob(const std::string &job_id) const;
  std::vector<ModelLibraryDownloadJobRecord> LoadModelLibraryDownloadJobs(
      const std::optional<std::string> &status = std::nullopt) const;
  void UpsertModelTrainingRun(const ModelTrainingRunRecord &run);
  std::optional<ModelTrainingRunRecord>
  LoadModelTrainingRun(const std::string &id) const;
  std::vector<ModelTrainingRunRecord>
  LoadModelTrainingRuns(bool pending_workflows_only = false) const;
  std::vector<ModelTrainingRunRecord> LoadModelTrainingRunSummaries() const;
  std::vector<ModelTrainingRunRecord> LoadPendingTrainingStoragePins() const;
  void UpsertModelTrainingJob(const ModelTrainingJobRecord &job);
  std::optional<ModelTrainingJobRecord>
  LoadModelTrainingJob(const std::string &job_id) const;
  std::vector<ModelTrainingJobRecord> LoadModelTrainingJobs(
      const std::optional<std::string> &status = std::nullopt) const;
  // Writes a skill record, changed versions and new package blobs together.
  void SaveSkillsFactorySkill(const SkillsFactorySkillRecord &skill,
                              const std::vector<SkillVersionRecord> &versions = {},
                              const std::vector<SkillPackageBlob> &packages = {});
  std::optional<SkillsFactorySkillRecord>
  LoadSkillsFactorySkill(const std::string &skill_id) const;
  std::vector<SkillsFactorySkillRecord> LoadSkillsFactorySkills() const;
  std::optional<SkillVersionRecord>
  LoadSkillVersion(const std::string &skill_id, int version) const;
  std::vector<SkillVersionRecord>
  LoadSkillVersions(const std::string &skill_id) const;
  std::vector<SkillVersionRecord> LoadAllSkillVersions() const;
  std::optional<SkillPackageBlob>
  LoadSkillPackage(const std::string &sha256) const;
  std::vector<PlaneSkillCatalogRecord> LoadPlaneSkillCatalog(
      const std::string& plane_name, const std::vector<std::string>& skill_ids) const;
  bool DeleteSkillsFactorySkill(const std::string &skill_id);
  void UpsertSkillsFactoryGroup(const SkillsFactoryGroupRecord &group);
  std::vector<SkillsFactoryGroupRecord> LoadSkillsFactoryGroups() const;
  bool DeleteSkillsFactoryGroup(const std::string &path);
  void UpsertPlaneSkillBinding(const PlaneSkillBindingRecord &binding);
  std::optional<PlaneSkillBindingRecord>
  LoadPlaneSkillBinding(const std::string &plane_name,
                        const std::string &skill_id) const;
  std::vector<PlaneSkillBindingRecord> LoadPlaneSkillBindings(
      const std::optional<std::string> &plane_name = std::nullopt,
      const std::optional<std::string> &skill_id = std::nullopt) const;
  bool DeletePlaneSkillBinding(const std::string &plane_name,
                               const std::string &skill_id);
  int DeletePlaneSkillBindingsForSkill(const std::string &skill_id);
  // Inserts a skill call. Expired calls are deleted first.
  void InsertSkillCall(const SkillCallRecord &call);
  // A call that has not expired.
  std::optional<SkillCallRecord> LoadSkillCall(const std::string &id) const;
  // The newest calls of one skill in a plane that have not expired, newest
  // first, at most `limit`.
  std::vector<SkillCallRecord> LoadRecentSkillCalls(const std::string &plane_name,
                                                    const std::string &skill_id,
                                                    int limit) const;
  // Writes the call when its stored status is `expected_status` and its
  // stored revision is `call.revision`; then `call.revision` grows by one.
  // Returns false when another request changed the call first. A completed
  // or failed call drops its journal and is kept for 30 days. An open device
  // call keeps the expiry of its insert (24 hours after its start).
  bool UpdateSkillCall(SkillCallRecord &call,
                       const std::string &expected_status);
  // The row of one skill data key, also an expired one.
  std::optional<SkillDataKeyRecord> LoadSkillDataKey(
      const std::string &plane_name, const std::string &owner_key,
      const std::string &root_skill_id, const std::string &key_sha256) const;
  // Writes the row of a key in one transaction. A key without a live row
  // (a new or an expired key) is written only while its namespace has fewer
  // than `max_live_keys` live rows; returns false then. A row is live when
  // it does not expire or expires after `now_ms`.
  bool UpsertSkillDataKey(const SkillDataKeyRecord &row, std::int64_t now_ms,
                          int max_live_keys);
  // At most `limit` rows of a namespace that expired at or before `now_ms`.
  std::vector<SkillDataKeyRecord> LoadExpiredSkillDataKeys(
      const std::string &plane_name, const std::string &owner_key,
      const std::string &root_skill_id, std::int64_t now_ms, int limit) const;
  bool DeleteSkillDataKey(const std::string &plane_name,
                          const std::string &owner_key,
                          const std::string &root_skill_id,
                          const std::string &key_sha256);
  // Stores a new grant; a grant id that is already stored throws. An earlier
  // active grant of the same plane, skill and package is revoked in the same
  // transaction.
  void InsertSkillEgressGrant(const SkillEgressGrantRecord &grant);
  // The grants of a skill on a plane, newest first, also revoked ones.
  std::vector<SkillEgressGrantRecord>
  LoadSkillEgressGrants(const std::string &plane_name,
                        const std::string &skill_id) const;
  // The active grant of a package: not revoked and not expired at `now_ms`.
  std::optional<SkillEgressGrantRecord>
  LoadActiveSkillEgressGrant(const std::string &plane_name,
                             const std::string &skill_id,
                             const std::string &package_sha256,
                             std::int64_t now_ms) const;
  // Marks one active grant revoked; false when there is no such grant.
  bool RevokeSkillEgressGrant(const std::string &plane_name,
                              const std::string &skill_id,
                              const std::string &grant_id);
  // Keeps the first reason when the model already blocks the version.
  void BlockSkillVersionForModel(const SkillModelBlockRecord &block);
  // The blocks of one model, of one skill, or of one model and one skill.
  std::vector<SkillModelBlockRecord> LoadSkillModelBlocks(
      const std::optional<std::string> &model_plane,
      const std::optional<std::string> &skill_id = std::nullopt) const;
  // Inserts a queued job in one transaction while the owner has fewer than
  // `max_open_per_owner` and the plane fewer than `max_open_per_plane` open
  // (queued or running) jobs. Returns "owner_limit" or "plane_limit" when a
  // limit stops the insert, else an empty text.
  std::string InsertSkillAuthoringJob(const SkillAuthoringJobRecord &job,
                                      int max_open_per_owner,
                                      int max_open_per_plane);
  std::optional<SkillAuthoringJobRecord>
  LoadSkillAuthoringJob(const std::string &id) const;
  // The newest jobs of a plane; with `owner_kind`, only the jobs of that
  // owner.
  std::vector<SkillAuthoringJobRecord> LoadSkillAuthoringJobs(
      const std::string &plane_name,
      const std::optional<std::string> &owner_kind,
      const std::optional<int> &owner_user_id, int limit) const;
  // Moves the oldest queued job to running and returns it.
  std::optional<SkillAuthoringJobRecord> ClaimQueuedSkillAuthoringJob();
  // Writes status, attempts and result when the stored status is
  // `expected_status`. Returns false when it is not.
  bool UpdateSkillAuthoringJob(const SkillAuthoringJobRecord &job,
                               const std::string &expected_status);
  // Sets updated_at of a running job. Returns false when the job is no
  // longer running (cancelled, finished or deleted).
  bool TouchSkillAuthoringJob(const std::string &id);
  // Cancels a queued or running job with `result_json`. Returns false when
  // the job is finished or absent.
  bool CancelSkillAuthoringJob(const std::string &id, const std::string &result_json);
  // Marks failed with `result_json` every running job whose updated_at is
  // older than `max_age_seconds`. Returns the count.
  int FailStaleSkillAuthoringJobs(int max_age_seconds, const std::string &result_json);
  // The finished jobs of the owner and session that no response has
  // reported yet, oldest first.
  std::vector<SkillAuthoringJobRecord> LoadSkillAuthoringNotices(
      const std::string &plane_name, const std::string &owner_kind,
      const std::optional<int> &owner_user_id, const std::string &session_id) const;
  void MarkSkillAuthoringJobsNotified(const std::vector<std::string> &ids);
  void UpsertInteractionSession(const InteractionSessionRecord &session);
  bool
  UpdateInteractionSessionVersioned(const InteractionSessionRecord &session,
                                    int expected_version);
  std::optional<InteractionSessionRecord>
  LoadInteractionSessionForOwner(const std::string &plane_name,
                                 const std::string &session_id,
                                 const std::string &owner_kind,
                                 const std::optional<int> &owner_user_id) const;
  std::optional<InteractionSessionRecord>
  LoadInteractionSessionForOwnerAnyPlane(
      const std::string &session_id, const std::string &owner_kind,
      const std::optional<int> &owner_user_id) const;
  std::vector<InteractionSessionRecord>
  LoadInteractionSessionsForUser(const std::string &plane_name,
                                 int user_id) const;
  std::vector<InteractionSessionRecord> LoadInteractionSessionsForOwner(
      const std::string &plane_name, const std::string &owner_kind,
      const std::optional<int> &owner_user_id) const;
  std::vector<InteractionMessageRecord> SearchInteractionMessagesForOwner(
      const std::string &plane_name, const std::string &owner_kind,
      const std::optional<int> &owner_user_id, const std::string &query,
      int limit) const;
  void UpsertInteractionSubjectBinding(const std::string &plane_name,
                                       const std::string &service_account_id,
                                       const std::string &subject_hash);
  bool HasInteractionSubjectBinding(const std::string &plane_name,
                                    const std::string &service_account_id,
                                    const std::string &subject_hash) const;
  std::vector<InteractionSessionRecord>
  LoadArchiveEligibleInteractionSessions(const std::string &cutoff_timestamp,
                                         int limit,
                                         const std::string &after_last_used_at,
                                         const std::string &after_session_id) const;
  void ReplaceInteractionMessages(
      const std::string &session_id,
      const std::vector<InteractionMessageRecord> &messages);
  std::vector<InteractionMessageRecord>
  LoadInteractionMessages(const std::string &session_id) const;
  void ReplaceInteractionSummaries(
      const std::string &session_id,
      const std::vector<InteractionSummaryRecord> &summaries);
  std::vector<InteractionSummaryRecord>
  LoadInteractionSummaries(const std::string &session_id) const;
  void UpsertInteractionArchive(const InteractionArchiveRecord &archive);
  std::optional<InteractionArchiveRecord>
  LoadInteractionArchiveForOwner(const std::string &plane_name,
                                 const std::string &session_id,
                                 const std::string &owner_kind,
                                 const std::optional<int> &owner_user_id) const;
  bool DeleteInteractionSessionForOwner(
      const std::string &plane_name, const std::string &session_id,
      const std::string &owner_kind, const std::optional<int> &owner_user_id);
  InteractionOwnerDataCounts CountInteractionDataForOwner(
      const std::string &plane_name, const std::string &owner_kind,
      const std::optional<int> &owner_user_id) const;
  // Starts a transaction that deletes all sessions of one owner in one plane.
  // Other changes of this store are part of the transaction until the result
  // is committed or destroyed. Destroy the result before this store.
  std::unique_ptr<InteractionOwnerRemoval> BeginInteractionOwnerRemoval(
      const std::string &plane_name, const std::string &owner_kind,
      const std::optional<int> &owner_user_id, int expected_sessions);
  // Changes stored plane records with removed placement fields to the current
  // format (see stored_placement_upgrade.h). Returns the changed count.
  int UpgradeStoredPlacement();
  // Gives the role "worker" of an older version its name "compute". Returns the
  // number of changed nodes.
  int UpgradeStoredNodeRoles();
  std::optional<std::string>
  LoadControllerSetting(const std::string &setting_key) const;
  void UpsertControllerSetting(const std::string &setting_key,
                               const std::string &setting_value);
  bool DeleteControllerSetting(const std::string &setting_key);
  // See retention_repository.h.
  void SaveRetention(const RetentionSettings &settings);
  // The plane runtime token (see plane_runtime_token.h).
  std::optional<std::string>
  LoadPlaneRuntimeToken(const std::string &plane_name) const;
  std::string LoadOrCreatePlaneRuntimeToken(const std::string &plane_name);
  std::string RotatePlaneRuntimeToken(const std::string &plane_name);
  // The controller secret of the private Knowledge Vault data of request
  // owners (owner scopes and skill data block ids). It stays in the
  // controller: never in desired state, assignments or responses.
  std::optional<std::string> LoadKnowledgeOwnerSecret() const;
  std::string LoadOrCreateKnowledgeOwnerSecret();
  bool DeleteModelLibraryDownloadJob(const std::string &job_id);
  bool DeleteModelTrainingJob(const std::string &job_id);
  void SaveModelTrainingJobOwner(const std::string &job_id, int owner_user_id);
  // Zero: the job has no user owner.
  int LoadModelTrainingJobOwner(const std::string &job_id) const;
  bool UpdatePlaneState(const std::string &plane_name,
                        const std::string &state);
  bool UpdatePlaneAppliedGeneration(const std::string &plane_name,
                                    int applied_generation);
  bool UpdatePlaneArtifactsRoot(const std::string &plane_name,
                                const std::string &artifacts_root);
  int EnsureHostAssignment(const HostAssignment& assignment);
  int SupersedeHostAssignmentsForPlane(const std::string &plane_name,
                                       const std::string &status_message);
  void UpsertNodeAvailabilityOverride(
      const NodeAvailabilityOverride &availability_override);
  std::optional<NodeAvailabilityOverride>
  LoadNodeAvailabilityOverride(const std::string &node_name) const;
  std::vector<NodeAvailabilityOverride> LoadNodeAvailabilityOverrides(
      const std::optional<std::string> &node_name = std::nullopt) const;
  void UpsertDiskRuntimeState(const DiskRuntimeState &runtime_state);
  std::optional<DiskRuntimeState>
  LoadDiskRuntimeState(const std::string &disk_name,
                       const std::string &node_name) const;
  std::vector<DiskRuntimeState> LoadDiskRuntimeStates(
      const std::optional<std::string> &plane_name = std::nullopt,
      const std::optional<std::string> &node_name = std::nullopt) const;
  void
  ReplaceRolloutActions(const std::string &plane_name, int desired_generation,
                        const std::vector<SchedulerRolloutAction> &actions);
  std::vector<RolloutActionRecord> LoadRolloutActions(
      const std::optional<std::string> &plane_name = std::nullopt,
      const std::optional<std::string> &target_node_name = std::nullopt,
      const std::optional<RolloutActionStatus> &status = std::nullopt) const;
  bool UpdateRolloutActionStatus(int action_id, RolloutActionStatus status,
                                 const std::string &status_message = "");
  void UpsertHostObservation(const HostObservation &observation);
  std::optional<HostObservation>
  LoadHostObservation(const std::string &node_name) const;
  std::vector<HostObservation> LoadHostObservations(
      const std::optional<std::string> &node_name = std::nullopt,
      const std::optional<std::string> &plane_name = std::nullopt) const;
  void AppendEvent(const EventRecord &event);
  std::vector<EventRecord>
  LoadEvents(const std::optional<std::string> &plane_name = std::nullopt,
             const std::optional<std::string> &node_name = std::nullopt,
             const std::optional<std::string> &worker_name = std::nullopt,
             const std::optional<std::string> &category = std::nullopt,
             int limit = 100, const std::optional<int> &since_id = std::nullopt,
             bool ascending = false) const;
  void UpsertSchedulerPlaneRuntime(const SchedulerPlaneRuntime &runtime);
  std::optional<SchedulerPlaneRuntime>
  LoadSchedulerPlaneRuntime(const std::string &plane_name) const;
  void ClearSchedulerPlaneRuntime(const std::string &plane_name);
  void UpsertSchedulerWorkerRuntime(const SchedulerWorkerRuntime &runtime);
  std::optional<SchedulerWorkerRuntime>
  LoadSchedulerWorkerRuntime(const std::string &worker_name) const;
  std::vector<SchedulerWorkerRuntime> LoadSchedulerWorkerRuntimes(
      const std::optional<std::string> &plane_name = std::nullopt) const;
  void UpsertSchedulerNodeRuntime(const SchedulerNodeRuntime &runtime);
  std::optional<SchedulerNodeRuntime>
  LoadSchedulerNodeRuntime(const std::string &node_name) const;
  std::vector<SchedulerNodeRuntime> LoadSchedulerNodeRuntimes(
      const std::optional<std::string> &plane_name = std::nullopt) const;
  void ReplaceHostAssignments(const std::vector<HostAssignment> &assignments);
  void EnqueueHostAssignments(const std::vector<HostAssignment> &assignments,
                              const std::string &supersede_reason = "");
  std::optional<HostAssignment> LoadHostAssignment(int assignment_id) const;
  std::optional<HostAssignment> LoadActiveTransferAssignment(
      const std::string& node_name, int assignment_id, int* cache_seconds = nullptr) const;
  std::vector<HostAssignment> LoadHostAssignments(
      const std::optional<std::string> &node_name = std::nullopt,
      const std::optional<HostAssignmentStatus> &status = std::nullopt,
      const std::optional<std::string> &plane_name = std::nullopt) const;
  // A worker that updates `busy_plane` claims only runtime requests. It does
  // not claim the requests of this plane or service. A worker with a running
  // model download sets `download_allowed` to false.
  std::optional<HostAssignment>
  ClaimNextHostAssignment(const std::string &node_name,
                          bool control_only = false,
                          bool workspace_release_allowed = true,
                          const std::string &busy_plane = {},
                          bool download_allowed = true);
  bool UpdateHostAssignmentProgress(int assignment_id,
                                    const std::string &progress_json);
  bool RenewHostAssignmentLease(int assignment_id);
  bool TransitionClaimedHostAssignment(int assignment_id,
                                       HostAssignmentStatus status,
                                       const std::string &status_message = "");
  bool CompactCompletedProxyAssignmentPayload(int assignment_id);
  void AbandonProxyAssignment(int assignment_id, const std::string& reason);
  bool RetryFailedHostAssignment(
      int assignment_id, const std::string &status_message = "",
      const std::optional<std::string> &desired_state_json = std::nullopt);
  void UpdateHostAssignmentStatus(int assignment_id,
                                  HostAssignmentStatus status,
                                  const std::string &status_message = "");

  std::optional<UserRecord> LoadPlaneOwnerUser(
    const std::string &plane_name) const;
  std::vector<ServiceAccountRecord> LoadServiceAccountsForPlane(
    const std::string &plane_name) const;
  PlaneMigrationBundle ExportPlaneMigrationData(
    const std::string &plane_name) const;

  const std::string &db_path() const;

private:
  // Deletes the runtime token and the service tokens. Part of the transaction
  // of the caller, with the audit records. `origin` is for these records.
  void DeletePlaneTokens(const std::string &plane_name, const std::string &origin);

  std::string db_path_;
  void *db_ = nullptr;
  std::unique_ptr<SkillsFactoryRepository> skills_factory_repository_;
};

std::string ToString(HostAssignmentStatus status);
HostAssignmentStatus ParseHostAssignmentStatus(const std::string &value);
std::string ToString(HostObservationStatus status);
HostObservationStatus ParseHostObservationStatus(const std::string &value);
std::string ToString(NodeAvailability availability);
NodeAvailability ParseNodeAvailability(const std::string &value);
std::string ToString(RolloutActionStatus status);
RolloutActionStatus ParseRolloutActionStatus(const std::string &value);

} // namespace naim

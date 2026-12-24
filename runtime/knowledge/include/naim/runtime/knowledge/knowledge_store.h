#pragma once

#include <filesystem>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "naim/knowledge/client_sync_access.h"
#include "naim/knowledge/knowledge_types.h"
#include "naim/runtime/knowledge/knowledge_index_links.h"

namespace rocksdb {
class WriteBatch;
class WriteBatchBase;
class WriteBatchWithIndex;
}

namespace naim::knowledge_runtime {

class ClientSyncPlaneWriteGuard;

class KnowledgeStore final {
public:
  explicit KnowledgeStore(std::filesystem::path store_path);
  KnowledgeStore(std::filesystem::path store_path, bool protected_plane,
                 bool read_only = false,
                 std::filesystem::path index_links_path = {});
  ~KnowledgeStore();

  KnowledgeStore(const KnowledgeStore&) = delete;
  KnowledgeStore& operator=(const KnowledgeStore&) = delete;

  void Open();
  nlohmann::json Status(const std::string& service_id,
                        naim::knowledge::KnowledgeSequence checkpoint_sequence = 0) const;
  nlohmann::json CompactStorage(bool force = false);
  nlohmann::json WriteBlock(const nlohmann::json& payload);
  nlohmann::json WriteLogSegments(const nlohmann::json& payload);
  nlohmann::json ReadBlock(const std::string& block_id) const;
  nlohmann::json ReadBlockForUsing(const std::string& block_id);

  nlohmann::json ResolveHead(const std::string& knowledge_id) const;
  // The by-id reads of a request: a block with a protected scope exists only
  // for a request that the controller admitted for that scope.
  nlohmann::json ReadBlock(const std::string& block_id,
                           const std::vector<std::string>& admitted_scopes) const;
  nlohmann::json ResolveHead(const std::string& knowledge_id,
                             const std::vector<std::string>& admitted_scopes) const;

  // The field of a request payload with the protected scopes that the
  // controller admitted (header naim::knowledge::kProtectedScopesHeader).
  static constexpr const char* kAdmittedScopesField = "_admitted_protected_scopes";
  static std::vector<std::string> AdmittedScopes(const nlohmann::json& payload);
  // Removes the protected scopes that the controller did not admit from
  // `scope_ids`, `scope_id` and `owner_scope` of a read request.
  static void RestrictProtectedScopes(nlohmann::json& payload);
  // The read access of the admitted scopes, for Neighbors.
  static nlohmann::json AdmittedAccess(const std::vector<std::string>& admitted_scopes);
  nlohmann::json UpdateHead(const std::string& knowledge_id,
                            const nlohmann::json& payload,
                            bool force_update_usage_time = false);

  nlohmann::json WriteRelation(const nlohmann::json& payload);
  nlohmann::json DeleteBlock(const std::string& block_id, const nlohmann::json& payload);
  nlohmann::json PurgeBlocks(const nlohmann::json& payload);
  nlohmann::json PurgeBlocksByPrefix(const nlohmann::json& payload);
  nlohmann::json DeleteRelation(const std::string& relation_id, const nlohmann::json& payload);
  nlohmann::json DeleteSource(const std::string& source_ref, const nlohmann::json& payload);
  nlohmann::json Cleanup(const nlohmann::json& payload);
  nlohmann::json
  Neighbors(const std::string &block_id,
            const nlohmann::json &access = nlohmann::json::object()) const;
  nlohmann::json Search(const nlohmann::json& payload) const;
  nlohmann::json Context(const nlohmann::json& payload) const;
  nlohmann::json BuildCapsule(const nlohmann::json& payload);
  nlohmann::json ReadCapsule(const std::string& capsule_id) const;
  nlohmann::json IngestSource(const nlohmann::json& payload);
  nlohmann::json WriteOverlay(const nlohmann::json& payload);
  nlohmann::json ScheduleReplicaMerge(const nlohmann::json& payload);
  nlohmann::json RunScheduledReplicaMerges(const nlohmann::json& payload);
  nlohmann::json TriggerReplicaMerge(const nlohmann::json& payload);
  nlohmann::json ReplicaMergeStatus(const std::string& plane_id) const;
  nlohmann::json ListReviewItems(const nlohmann::json& payload) const;
  nlohmann::json DecideReviewItem(const std::string& review_id, const nlohmann::json& payload);
  nlohmann::json RunRepair(const nlohmann::json& payload);
  nlohmann::json MarkdownExport(const nlohmann::json& payload) const;
  nlohmann::json MarkdownImport(const nlohmann::json& payload);
  nlohmann::json GraphActivity(const nlohmann::json& payload) const;
  nlohmann::json RecordContextIncluded(const nlohmann::json& payload) const;
  void RecordGraphActivity(const nlohmann::json& payload, const std::string& type,
      const std::string& block_id = "", const nlohmann::json& relation = nlohmann::json::object()) const;
  nlohmann::json GraphOverview(const nlohmann::json& payload) const;
  nlohmann::json GraphNeighborhood(const nlohmann::json& payload) const;
  nlohmann::json CatalogUpsert(const nlohmann::json& payload);
  nlohmann::json CatalogQuery(const nlohmann::json& payload) const;
  // A page of the current blocks (heads) that the request may see, with the
  // service fields of each block: the number of its relations and whether a
  // catalog object names its knowledge id. The office reflection of a plane
  // uses it to find blocks without relations or without a catalog entry.
  // Payload: plane_id, selected_knowledge_ids, after (the `next` of the last
  // page), limit (an integer; the scan uses 1 to 100). It reads no block body
  // and writes nothing.
  nlohmann::json StructureScan(const nlohmann::json& payload) const;
  nlohmann::json QueryRoute(const nlohmann::json& payload) const;
  nlohmann::json ReconcileDailyReplicaSchedules(const nlohmann::json& payload);
  nlohmann::json ClientSyncExport(const nlohmann::json& payload) const;
  nlohmann::json ClientSyncPush(const nlohmann::json& payload);
  nlohmann::json ClientSyncExport(const nlohmann::json& payload,
      const naim::knowledge::ClientSyncAccessContext& access) const;
  nlohmann::json ClientSyncPush(const nlohmann::json& payload,
      const naim::knowledge::ClientSyncAccessContext& access);

  nlohmann::json RecalculationUsageIndexs();
  nlohmann::json CleanUnusageData(const nlohmann::json& payload);
  nlohmann::json SetRecomendetStorageSize(const nlohmann::json& payload);
  nlohmann::json SetRecomendetStorageSize(const unsigned long long sizeInBytes);
  nlohmann::json SetExtraWeightByType(const nlohmann::json& payload);

  unsigned long long GetAvailableSpace() const;

private:
  bool GraphBlockVisible(const nlohmann::json &block,
                         const nlohmann::json &access) const;
  // The stored relations of a block (at most kMaxCountedRelations in each
  // direction) and the relations that the index derives from its text.
  std::size_t CountRelations(const RocksDbJsonRepository::ReadView& view,
                             const KnowledgeIndexLinks::View& derived,
                             const nlohmann::json& block) const;
  // True when a catalog object names `knowledge_id`.
  static bool IsCataloged(const RocksDbJsonRepository::ReadView& view,
                          const std::string& knowledge_id);
  // Writes the knowledge id index of the catalog objects that were stored
  // before the index existed. It runs once.
  void BuildCatalogKnowledgeIndex();
  static constexpr std::size_t kMaxCountedRelations = 64;
  static constexpr std::size_t kMaxDerivedRelationReads = 512;
  static constexpr std::size_t kMaxScanHeadReads = 2000;
  static constexpr std::size_t kScanHeadPage = 64;
  static constexpr int kDefaultScanLimit = 20;
  static constexpr int kMaxScanLimit = 100;
  nlohmann::json ReadGraph(const nlohmann::json& payload, bool overview) const;

  /**
   * @brief UpdateHeadImpl updates the JSON value of the block header.
   * @param block The data of the actual block.
   * @param created_at_utc The timestamp when the block was created.
   * @param updated_at_utc The last read timestamp used for AI processing.
   * @param prune_flag A marker indicating whether the data is deprecated.
   * @param obsolescence_index The calculated index of obsolescence.
   * @return The header object that was inserted into the database.
   */
  knowledge::KnowledgeHead UpdateHeadImpl(const knowledge::KnowledgeBlock& block,
                                          int created_at_utc,
                                          int updated_at_utc,
                                          int expires_at_utc,
                                          bool prune_flag,
                                          double obsolescence_index,
                                          rocksdb::WriteBatchBase* batch = nullptr,
                                          rocksdb::WriteBatchWithIndex* pending = nullptr);

  /**
   * @brief MarkAsUsedHeadImpl updates the JSON value of the block header (only updated_at_utc to now).
   */
  void MarkAsUsedHeadImpl(const std::string& knowledge_id);

  /**
   * @brief RecalculationUsageIndexImpl
   * is an internal method that performs the actual recalculation of usage indices
   * It returns a pair where the first element is the new usage index value
   * and the second element is a boolean indicating whether the recalculation was successful.
   * @param blockHead An optional JSON object representing the head of a knowledge block.
   *  This may contain metadata or other relevant information needed for the recalculation process.
   * @return std::pair<double, bool> - A pair containing the new usage index and a success flag.
   */
  std::pair<double, bool>
  RecalculationUsageIndexImpl(const nlohmann::json& blockHead,
                              unsigned long long available_size,
                              double alpha = 0.5,
                              double beta = 0.5,
                              double gamma = 0,
                              unsigned long long recomendet_size = 1 * 1024 * 1024 * 1024,
                              bool use_extra_weight_by_type = false) const;

  double getExtraWeightByType(const std::string &type) const;

  std::string UtcNow() const;
  std::string NewId(const std::string& prefix) const;
  // Gives a new block its id before the checks, so that they see the final ids.
  nlohmann::json WithBlockId(nlohmann::json record) const;
  naim::knowledge::KnowledgeSequence LatestEventSequence(
      rocksdb::WriteBatchWithIndex* pending = nullptr) const;
  void EnsureLineageMetadata();
  void BuildSourceRevisionIndex();
  static std::string SourceRevisionKey(const nlohmann::json& block);
  bool IsCurrentSourceRevision(const nlohmann::json& block) const;
  std::string EventChainHash(naim::knowledge::KnowledgeSequence sequence,
      rocksdb::WriteBatchWithIndex* pending = nullptr) const;
  static std::string RetrievalTermPrefix(
    const std::string& plane_id,
    const std::string& term);
  static std::string ScopedRetrievalTermPrefix(
    const std::string& plane_id, const std::string& scope_id, const std::string& term);
  void IndexInteractionBlock(
    rocksdb::WriteBatchBase& batch,
    const nlohmann::json& block) const;
  void RemoveInteractionBlockIndex(
    rocksdb::WriteBatchBase& batch,
    const nlohmann::json& block) const;
  naim::knowledge::KnowledgeSequence LastCheckpointSequence(
    const std::string& plane_id, const std::string& capsule_id) const;
  naim::knowledge::KnowledgeSequence AppendEvent(
    const std::string& type,
    const std::vector<std::string>& knowledge_ids,
    const std::vector<std::string>& block_ids,
    const nlohmann::json& payload,
    rocksdb::WriteBatchWithIndex* pending = nullptr);
  naim::knowledge::KnowledgeSequence AppendEventToBatch(
    rocksdb::WriteBatchBase& batch,
    naim::knowledge::KnowledgeSequence sequence,
    std::string& previous_hash,
    const std::string& type,
    const std::vector<std::string>& knowledge_ids,
    const std::vector<std::string>& block_ids,
    const nlohmann::json& payload,
    bool update_latest_sequence = true);
  void PersistReviewItem(const naim::knowledge::ReviewItem& item,
      rocksdb::WriteBatchWithIndex* pending = nullptr);
  // The scope rule of naim::knowledge::KnowledgeScopeAllowed. `owner_scope`
  // is the `owner_scope` field of a request.
  bool ScopeAllowed(
    const nlohmann::json& record_scope_ids,
    const std::vector<std::string>& requested_scope_ids,
    const std::string& owner_scope = {}) const;
  // The `owner:` scope that a request names in its field `owner_scope`.
  static std::string RequestOwnerScope(const nlohmann::json& payload);
  static std::vector<std::string> JsonStringArray(const nlohmann::json& value);
  static std::string JsonText(const nlohmann::json& value);
  static std::string NormalizeTerm(const std::string& value);
  // True for a deleted block, relation or catalog record.
  static bool IsDeletedRecord(const nlohmann::json& value);
  static std::string MarkdownEscape(const std::string& value);
  bool ProtectedPlaneRequested(const nlohmann::json& payload) const;
  nlohmann::json BuildProtectedReplicaMergeSkip(
    const std::string& plane_id,
    const std::string& capsule_id);

  bool ClientSyncBlockOwned(const nlohmann::json& block,
      const naim::knowledge::ClientSyncAccessContext& access) const;
  bool ClientSyncBlockVisible(const nlohmann::json& block,
      const naim::knowledge::ClientSyncAccessContext& access) const;
  bool ClientSyncRelationVisible(const nlohmann::json& relation,
      const naim::knowledge::ClientSyncAccessContext& access) const;
  nlohmann::json ClientSyncRelationRecord(const nlohmann::json& relation,
      const naim::knowledge::ClientSyncAccessContext& access) const;
  // The write of WriteBlock without its limit. For the writes of the store itself.
  nlohmann::json WriteBlockRecord(const nlohmann::json& payload,
      rocksdb::WriteBatchWithIndex* pending = nullptr);
  nlohmann::json WriteRelationWithAccess(const nlohmann::json& payload,
      const naim::knowledge::ClientSyncAccessContext* access,
      rocksdb::WriteBatchWithIndex* pending = nullptr);
  void IndexClientSyncRelationWrite(rocksdb::WriteBatchBase& batch,
      const nlohmann::json& relation, const nlohmann::json& client_record,
      const naim::knowledge::ClientSyncAccessContext& access) const;
  void IndexClientSyncBlockDeletion(rocksdb::WriteBatch& batch,
      const nlohmann::json& block) const;
  void IndexClientSyncRelationDeletion(rocksdb::WriteBatch& batch,
      const nlohmann::json& relation) const;
  std::string ClientSyncFingerprint(
      const naim::knowledge::ClientSyncAccessContext& access) const;
  nlohmann::json ClientSyncDecodeCursor(const std::string& cursor,
      const std::string& scope, const std::string& kind) const;
  // The answer to a write that a request with `plane_only` or `private_closed`
  // cannot do. It has no data of a stored record.
  static nlohmann::json Refused();
  // The item of `conflicts` for a write of a push batch that is not stored.
  static nlohmann::json PushConflict(const nlohmann::json& write,
                                     const std::string& reason,
                                     const nlohmann::json& local_payload,
                                     const nlohmann::json& remote_payload);
  // The blocks and the relations of a proposal.
  using ProposalRecords = std::pair<std::vector<nlohmann::json>, std::vector<nlohmann::json>>;
  // Nothing if one record is refused.
  std::optional<ProposalRecords> AdmitProposal(const ClientSyncPlaneWriteGuard& guard,
                                               const nlohmann::json& overlay) const;
  int WriteProposal(const ProposalRecords& records, rocksdb::WriteBatchWithIndex& pending);
  // The fields of a request that limit it to a plane. Empty without a limit.
  static nlohmann::json PlaneLimit(const nlohmann::json& request);
  std::string ClientSyncEncodeCursor(const nlohmann::json& position,
      const std::string& scope, const std::string& kind) const;

  struct ActivityRecord {
    nlohmann::json event;
    std::chrono::steady_clock::time_point time;
    std::size_t bytes;
  };
  mutable std::mutex activity_mutex_;
  mutable std::deque<ActivityRecord> activity_;
  mutable std::size_t activity_bytes_ = 0;
  mutable std::int64_t activity_sequence_ = 0;
  mutable std::string activity_stream_id_;
  std::unique_ptr<RocksDbJsonRepository> repository_;
  mutable std::recursive_mutex mutation_mutex_;
  std::unique_ptr<KnowledgeIndexLinks> index_links_;
  std::filesystem::path index_links_path_;
  bool protected_plane_ = false;
  bool read_only_ = false;
};

}  // namespace naim::knowledge_runtime

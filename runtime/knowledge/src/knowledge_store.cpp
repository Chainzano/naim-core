#include "naim/runtime/knowledge/knowledge_store.h"
#include "naim/knowledge/context_budget.h"
#include "naim/runtime/knowledge/knowledge_index_links.h"

#include "naim/knowledge/client_sync_access_codec.h"
#include "naim/runtime/knowledge/client_sync_plane_filter.h"
#include "naim/runtime/knowledge/client_sync_plane_write_guard.h"
#include "naim/runtime/knowledge/client_sync_write_check.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <cmath>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <thread>
#include <rocksdb/utilities/write_batch_with_index.h>
#include <rocksdb/write_batch.h>
#include "naim/runtime/knowledge/knowledge_server.h"

#include "naim/runtime/knowledge/knowledge_store_keys.h"
#include "naim/runtime/knowledge/knowledge_text_processor.h"
#include "naim/runtime/knowledge/private_record_guard.h"
#include "naim/runtime/knowledge/rocksdb_json_repository.h"
#include "naim/security/crypto_utils.h"


namespace naim::knowledge_runtime {

namespace {

std::string SourceRevisionIndexKey(const std::string& kind, const std::string& ref,
                                   const std::set<std::string>& scopes,
                                   const std::string& owner_plane) {
  return "source_current:" + naim::ComputeSha256Hex(
      nlohmann::json::array({kind, ref, scopes, owner_plane}).dump());
}

std::string BlockSearchText(const nlohmann::json& block) {
  return KnowledgeTextProcessor::Lowercase(
    block.value("title", std::string{}) + "\n" +
    block.value("body", std::string{}) + "\n" +
    block.value("knowledge_id", std::string{}) + "\n" +
    block.value("block_id", std::string{}));
}

std::string RelationSearchText(const nlohmann::json& relation) {
  return KnowledgeTextProcessor::Lowercase(
    relation.value("relation_id", std::string{}) + "\n" +
    relation.value("type", std::string{}) + "\n" +
    relation.value("from_block_id", std::string{}) + "\n" +
    relation.value("to_block_id", std::string{}));
}

std::string JsonPayloadHash(const nlohmann::json& payload) {
  return "sha256:" + naim::ComputeSha256Hex(payload.dump());
}

std::vector<std::string> QueryTerms(const std::string& query) {
  constexpr std::size_t kMaximumQueryTerms = 32;
  constexpr std::size_t kMaximumTermBytes = 128;
  static const std::set<std::string> kIgnoredTerms = {
    "a", "an", "and", "are", "for", "in", "is", "of", "on", "or", "the",
    "to", "with",
  };
  std::vector<std::string> terms;
  std::set<std::string> seen;
  std::string current;
  bool term_too_long = false;
  const auto flush = [&]() {
    if (!term_too_long && current.size() >= 2 &&
        kIgnoredTerms.find(current) == kIgnoredTerms.end() &&
        seen.insert(current).second) {
      terms.push_back(current);
    }
    current.clear();
    term_too_long = false;
  };
  for (char ch : KnowledgeTextProcessor::TermText(query)) {
    if (ch != ' ') {
      if (current.size() < kMaximumTermBytes) {
        current.push_back(ch);
      } else {
        term_too_long = true;
      }
    } else {
      flush();
      if (terms.size() >= kMaximumQueryTerms) {
        return terms;
      }
    }
  }
  flush();
  return terms;
}

int TokenSearchScore(
  const std::string& lowered_query,
  const std::vector<std::string>& query_terms,
  const std::string& text,
  int token_weight) {
  if (lowered_query.empty()) {
    return 0;
  }
  int score = text.find(lowered_query) != std::string::npos ? 100 : 0;
  for (const auto& term : query_terms) {
    if (text.find(term) != std::string::npos) {
      score += token_weight;
    }
  }
  return score;
}

}  // namespace

KnowledgeStore::KnowledgeStore(std::filesystem::path store_path)
  : KnowledgeStore(std::move(store_path), false) {}

KnowledgeStore::KnowledgeStore(std::filesystem::path store_path,
                               bool protected_plane, bool read_only,
                               std::filesystem::path index_links_path)
    : repository_(std::make_unique<RocksDbJsonRepository>(std::move(store_path),
                                                          read_only)),
      index_links_path_(index_links_path.empty()
                            ? std::filesystem::path(
                                  repository_->path().string() + ".index-links")
                            : std::move(index_links_path)),
      protected_plane_(protected_plane), read_only_(read_only) {}

KnowledgeStore::~KnowledgeStore() = default;

void KnowledgeStore::Open() {
  repository_->Open();
  index_links_ = std::make_unique<KnowledgeIndexLinks>(
      *repository_, mutation_mutex_, read_only_, index_links_path_);
  if (read_only_) {
    if (repository_->GetRaw("meta:lineage_id").value_or("").empty() ||
        repository_->GetRaw("meta:retrieval_index_version").value_or("") != "4") {
      throw std::runtime_error("read-only knowledge archive lacks lineage or retrieval index");
    }
    index_links_->Start();
    return;
  }
  EnsureLineageMetadata();
  if (!repository_->GetRaw("meta:client_sync_cursor_key").has_value()) {
    repository_->PutRaw("meta:client_sync_cursor_key", naim::RandomTokenBase64(32));
    const bool legacy = !repository_->ScanKeys("blocks:", 1).empty() ||
                        !repository_->ScanKeys("edges_out:", 1).empty();
    repository_->PutRaw("meta:client_sync_legacy_admission_pending", legacy ? "1" : "0");
  }
  if (repository_->GetRaw("meta:retrieval_index_version").value_or("") != "4") {
    repository_->PutRaw("meta:retrieval_index_state", "building");
    std::string cursor;
    while (true) {
      const auto rows = repository_->ScanJsonPage("blocks:", cursor, 256);
      if (rows.empty()) break;
      rocksdb::WriteBatch batch;
      for (const auto& [key, block] : rows) {
        if (!IsDeletedRecord(block)) {
          KnowledgeTextProcessor::IndexTerms(batch, block);
          IndexInteractionBlock(batch, block);
        }
      }
      if (batch.Count() > 0) repository_->Write(batch, "build scoped retrieval index");
      cursor = rows.back().first;
    }
    repository_->PutRaw("meta:retrieval_index_version", "4");
  }
  repository_->PutRaw("meta:retrieval_index_state", "ready");
  BuildCatalogKnowledgeIndex();
  BuildSourceRevisionIndex();
  index_links_->Start();
}

std::string KnowledgeStore::SourceRevisionKey(const nlohmann::json& block) {
  if (block.value("type", "") != "source" || block.value("created_by", "") != "source-ingest") {
    return {};
  }
  const auto payload = block.value("payload", nlohmann::json::object());
  if (!payload.is_object()) {
    return {};
  }
  const auto ref = payload.value("source_ref", std::string{});
  if (ref.empty()) {
    return {};
  }
  const auto scopes = JsonStringArray(block.value("scope_ids", nlohmann::json::array()));
  return SourceRevisionIndexKey(payload.value("source_kind", ""), ref,
                                std::set<std::string>(scopes.begin(), scopes.end()),
                                block.value("owner_plane_id", ""));
}

bool KnowledgeStore::IsCurrentSourceRevision(const nlohmann::json& block) const {
  const auto key = SourceRevisionKey(block);
  if (key.empty()) {
    return true;
  }
  const auto current = repository_->GetRaw(key);
  return !current || *current == block.value("block_id", "");
}

void KnowledgeStore::BuildSourceRevisionIndex() {
  constexpr char kVersionKey[] = "meta:source_revision_index_version";
  if (repository_->GetRaw(kVersionKey).value_or("") == "1") {
    return;
  }
  // Existing ingests lack a revision index. Build it once outside retrieval.
  for (const std::string prefix : {"sources:", "tombstones:sources:"}) {
    std::string cursor;
    while (true) {
      const auto rows = repository_->ScanJsonPage(prefix, cursor, 256);
      if (rows.empty()) {
        break;
      }
      std::map<std::string, std::pair<std::string, std::string>> latest;
      for (const auto& [key, record] : rows) {
        const auto block_id = record.value("block_id", std::string{});
        const auto block = repository_->GetJson("blocks:" + block_id);
        if (!block) {
          continue;
        }
        const auto revision_key = SourceRevisionKey(*block);
        if (revision_key.empty()) {
          continue;
        }
        auto [entry, inserted] = latest.try_emplace(revision_key);
        if (inserted) {
          const auto prior_id = repository_->GetRaw(revision_key);
          if (prior_id) {
            const auto prior = repository_->GetJson("blocks:" + *prior_id);
            entry->second = {prior ? prior->value("created_at", "") : "", *prior_id};
          }
        }
        const auto revision = std::make_pair(block->value("created_at", std::string{}), block_id);
        entry->second = std::max(entry->second, revision);
      }
      rocksdb::WriteBatch batch;
      for (const auto& [key, revision] : latest) {
        batch.Put(key, revision.second);
      }
      if (batch.Count() != 0) {
        repository_->Write(batch, "build source revision index");
      }
      cursor = rows.back().first;
    }
  }
  repository_->PutRaw(kVersionKey, "1");
}

nlohmann::json KnowledgeStore::Status(
  const std::string& service_id,
  naim::knowledge::KnowledgeSequence checkpoint_sequence) const {
  const auto latest_sequence = LatestEventSequence();
  const auto effective_checkpoint = checkpoint_sequence > 0
      ? std::min(checkpoint_sequence, latest_sequence)
      : latest_sequence;
  nlohmann::json lineage_baseline = nullptr;
  if (const auto stored = repository_->GetRaw("meta:lineage_baseline");
      stored.has_value()) {
    lineage_baseline = nlohmann::json::parse(*stored, nullptr, false);
    if (lineage_baseline.is_discarded()) {
      lineage_baseline = nlohmann::json{
        {"mode", "invalid-metadata"},
      };
    }
  }
  return nlohmann::json{
      {"service_id", service_id},
      {"status", "ready"},
      {"store_profile", read_only_ ? "archive-read-only" : "canonical-shard"},
      {"read_only", read_only_},
      {"storage_engine", "rocksdb"},
      {"store_path", repository_->path().string()},
      {"storage_metrics", repository_->StorageMetrics()},
      {"schema_version", "knowledge.v2"},
      {"retrieval_index_version", 4},
      {"index_links",
       index_links_ ? index_links_->Status() : nlohmann::json::object()},
      {"retrieval_index_state",
       repository_->GetRaw("meta:retrieval_index_state").value_or("unknown")},
      {"index_epoch", "idx_" + std::to_string(latest_sequence)},
      {"latest_event_sequence", latest_sequence},
      {"lineage_id", repository_->GetRaw("meta:lineage_id").value_or("")},
      {"lineage_baseline", lineage_baseline},
      {"head_event_hash", EventChainHash(latest_sequence)},
      {"checkpoint_sequence", effective_checkpoint},
      {"checkpoint_event_hash", EventChainHash(effective_checkpoint)},
  };
}

nlohmann::json KnowledgeStore::CompactStorage(bool force) {
  return repository_->CompactStorage(force);
}

nlohmann::json KnowledgeStore::WithBlockId(nlohmann::json record) const {
  if (const auto id = record.find("block_id"); id == record.end() || *id == "") {
    record["block_id"] = NewId("blk");
  }
  return record;
}

nlohmann::json KnowledgeStore::WriteBlock(const nlohmann::json& payload) {
  std::lock_guard lock(mutation_mutex_);
  const auto record = WithBlockId(payload);
  const auto block = naim::knowledge::KnowledgeJsonCodec::BlockFromJson(record);
  return PrivateRecordGuard(*repository_, record).AdmitWrite(block) ? WriteBlockRecord(record)
                                                                    : Refused();
}

nlohmann::json KnowledgeStore::WriteBlockRecord(const nlohmann::json& payload, rocksdb::WriteBatchWithIndex* pending) {
  std::lock_guard lock(mutation_mutex_);
  auto block = naim::knowledge::KnowledgeJsonCodec::BlockFromJson(payload);
  if (block.text_index_mode != "full" && block.text_index_mode != "none") {
    throw std::runtime_error("text_index_mode must be full or none");
  }
  if (block.owner_plane_id.empty()) {
    block.owner_plane_id = payload.value("plane_id", std::string{});
  }
  block.knowledge_id = KnowledgeStoreKeys::KnowledgeId(block.knowledge_id, block.block_id);
  if (payload.contains("expected_version_id")) {
    if (!payload.at("expected_version_id").is_string()) {
      throw std::runtime_error("expected_version_id must be a string");
    }
    // A deleted block has no current version: "" creates it again.
    const auto existing = repository_->GetJson("blocks:" + block.block_id, pending);
    const auto current = existing.has_value() && !IsDeletedRecord(*existing)
        ? existing->value("version_id", std::string{}) : std::string{};
    if (current != payload.at("expected_version_id").get<std::string>()) {
      return nlohmann::json{{"status", "version_conflict"},
                            {"current_version_id", current}};
    }
    block.version_id = NewId("v");
  }
  if (block.version_id.empty()) {
    block.version_id = "v1";
  }
  if (block.created_at.empty()) {
    block.created_at = UtcNow();
  }
  if (block.created_by.empty()) {
    block.created_by = "naim-knowledged";
  }
  if (block.content_hash.empty()) {
    block.content_hash = naim::ComputeSha256Hex(block.title + "\n" + block.body);
  }

  // An identical rewrite changes nothing; a deleted block is written again.
  if (const auto existing = repository_->GetJson("blocks:" + block.block_id, pending);
      existing.has_value() && !IsDeletedRecord(*existing) &&
      existing->value("version_id", std::string{}) == block.version_id &&
      existing->value("knowledge_id", std::string{}) == block.knowledge_id &&
      existing->value("content_hash", std::string{}) == block.content_hash &&
      existing->value("owner_plane_id", std::string{}) ==
          block.owner_plane_id &&
      existing->value("scope_ids", nlohmann::json::array()) ==
          nlohmann::json(block.scope_ids) &&
      existing->value("payload", nlohmann::json::object()) == block.payload) {
    return nlohmann::json{
      {"block", *existing},
      {"event_sequence", LatestEventSequence(pending)},
      {"idempotent", true},
    };
  }

  if (const auto previous = repository_->GetJson("blocks:" + block.block_id, pending);
      previous && previous->value("knowledge_id", "") != block.knowledge_id)
    throw std::invalid_argument(
        "block id belongs to a different knowledge object");
  rocksdb::WriteBatch local_batch;
  rocksdb::WriteBatchBase& batch = pending
      ? static_cast<rocksdb::WriteBatchBase&>(*pending) : local_batch;
  auto old_header = repository_->GetJson("heads:" + block.knowledge_id, pending);
  time_t current_time = time(0);

  auto head = UpdateHeadImpl(
      block,
      (old_header.has_value())
          ? old_header->value("created_at_utc", current_time)
          : current_time,
      (old_header.has_value())
          ? old_header->value("updated_at_utc", current_time)
          : current_time,
      (old_header.has_value()) ? old_header->value("expires_at_utc", 0) : 0,

      false, 0, &batch, pending);

  const auto block_json = naim::knowledge::KnowledgeJsonCodec::ToJson(block);
  const auto head_json = naim::knowledge::KnowledgeJsonCodec::ToJson(head);
  if (const auto existing = repository_->GetJson("blocks:" + block.block_id, pending);
      existing.has_value()) {
    RemoveInteractionBlockIndex(batch, *existing);
    for (const auto& term : KnowledgeTextProcessor::TermsForBlock(*existing)) {
      batch.Delete("terms:" + term + ":" + block.block_id);
    }
  }
  batch.Delete("tombstones:blocks:" + block.block_id);
  batch.Put("blocks:" + block.block_id, block_json.dump());
  batch.Put("heads:" + block.knowledge_id, head_json.dump());
  KnowledgeTextProcessor::IndexTerms(batch, block_json);
  IndexInteractionBlock(batch, block_json);
  const auto block_reference = nlohmann::json{{"block_id", block.block_id}}.dump();
  for (const auto& scope_id : block.scope_ids) {
    batch.Put("acl:" + scope_id + ":" + block.block_id, block_reference);
  }
  auto sequence = LatestEventSequence(pending);
  auto previous_hash = EventChainHash(sequence, pending);
  const auto block_sequence = AppendEventToBatch(
    batch,
    ++sequence,
    previous_hash,
    "block.created",
    {block.knowledge_id},
    {block.block_id},
    nlohmann::json{{"block_id", block.block_id}, {"knowledge_id", block.knowledge_id}},
    false);
  const auto head_sequence = AppendEventToBatch(
    batch,
    ++sequence,
    previous_hash,
    "head.updated",
    {block.knowledge_id},
    {block.block_id},
    nlohmann::json{{"knowledge_id", block.knowledge_id}, {"head_block_id", block.block_id}});
  if (!pending) {
    repository_->Write(local_batch, "write knowledge block");
  }
  return nlohmann::json{
    {"block", block_json},
    {"head", head_json},
    {"event_sequence", head_sequence},
    {"block_event_sequence", block_sequence},
    {"head_event_sequence", head_sequence},
  };
}

nlohmann::json KnowledgeStore::WriteLogSegments(const nlohmann::json& payload) {
  const auto segments = payload.value("segments", nlohmann::json::array());
  if (!segments.is_array() || segments.empty()) {
    throw std::runtime_error("log segment ingest requires a non-empty segments array");
  }
  if (segments.size() > 100) {
    throw std::runtime_error("log segment ingest accepts at most 100 segments per request");
  }

  struct PreparedSegment {
    std::string segment_id;
    std::string watcher_id;
    std::uint64_t first_sequence = 0;
    std::uint64_t last_sequence = 0;
    knowledge::KnowledgeBlock block;
    nlohmann::json block_json;
    std::string serialized_block;
  };

  std::vector<PreparedSegment> prepared;
  prepared.reserve(segments.size());
  std::set<std::string> request_ids;
  for (const auto& segment : segments) {
    if (!segment.is_object()) {
      throw std::runtime_error("every log segment must be an object");
    }
    const auto segment_id = segment.value("id", std::string{});
    const auto watcher_id = segment.value("watcher_id", std::string{});
    const auto source = segment.value("source", std::string{});
    const auto events = segment.value("events", nlohmann::json::array());
    if (segment_id.empty() || watcher_id.empty() || source.empty() || !events.is_array()) {
      throw std::runtime_error("log segment requires id, watcher_id, source, and events");
    }
    if (events.empty() || events.size() > 10000) {
      throw std::runtime_error("log segment events must contain between 1 and 10000 records");
    }
    if (segment.dump().size() > 4U * 1024U * 1024U) {
      throw std::runtime_error("serialized log segment exceeds the 4 MiB ingest limit");
    }
    if (!request_ids.insert(segment_id).second) {
      throw std::runtime_error("log segment ingest request contains duplicate ids");
    }

    const auto block_id = "sentinel.log-segment." + segment_id;
    auto block = naim::knowledge::KnowledgeJsonCodec::BlockFromJson(nlohmann::json{
      {"block_id", block_id},
      {"knowledge_id", block_id},
      {"version_id", "v1"},
      {"type", "sentinel-log-segment"},
      {"text_index_mode", "none"},
      {"title", "Sentinel log segment " + segment_id},
      {"body", "Sentinel log segment from " + watcher_id + " source " + source},
      {"payload", segment},
      {"content_hash", segment.value("content_hash", std::string{})},
      {"scope_ids", payload.value("scope_ids", nlohmann::json::array({"sentinel"}))},
      {"source_ids", nlohmann::json::array({watcher_id})},
      {"created_by", "sentinel-orchestrator"},
      {"owner_plane_id", payload.value("plane_id", std::string{})},
    });
    if (block.created_at.empty()) {
      block.created_at = UtcNow();
    }
    if (block.content_hash.empty()) {
      block.content_hash = naim::ComputeSha256Hex(block.title + "\n" + block.body);
    }
    prepared.push_back(PreparedSegment{
      segment_id,
      watcher_id,
      segment.value("first_sequence", std::uint64_t{0}),
      segment.value("last_sequence", std::uint64_t{0}),
      std::move(block),
      {},
      {},
    });
    prepared.back().block_json =
      naim::knowledge::KnowledgeJsonCodec::ToJson(prepared.back().block);
    prepared.back().serialized_block = prepared.back().block_json.dump();
  }

  // Parsing, size validation and serialization are pure per-request work. Keep them outside the
  // global event-chain mutation lock so independent HTTP workers can prepare their RocksDB values
  // concurrently. Idempotency reads, sequence allocation and the atomic WriteBatch remain
  // serialized below.
  std::lock_guard lock(mutation_mutex_);
  std::map<std::string, std::optional<std::uint64_t>> watcher_sequences;
  for (const auto& item : prepared) {
    watcher_sequences.try_emplace(item.watcher_id, std::nullopt);
  }
  std::vector<std::string> watcher_sequence_keys;
  watcher_sequence_keys.reserve(watcher_sequences.size());
  for (const auto& [watcher_id, _] : watcher_sequences) {
    watcher_sequence_keys.push_back(KnowledgeStoreKeys::SentinelWatcherSequenceKey(watcher_id));
  }
  const auto persisted_watcher_sequences = repository_->MultiGetJson(watcher_sequence_keys);
  std::size_t watcher_index = 0;
  for (auto& [watcher_id, sequence] : watcher_sequences) {
    const auto& persisted = persisted_watcher_sequences[watcher_index++];
    if (persisted.has_value() &&
        persisted->value("watcher_id", std::string{}) == watcher_id &&
        persisted->contains("last_sequence") &&
        persisted->at("last_sequence").is_number_unsigned()) {
      sequence = persisted->at("last_sequence").get<std::uint64_t>();
    }
  }

  // A durable per-Watcher sequence frontier proves that a strictly newer, non-overlapping
  // segment cannot already exist. This avoids two RocksDB idempotency reads for the normal append
  // path without rebuilding or retaining one process-memory entry per historical segment. Missing,
  // legacy, overlapping and replayed ranges continue through the exact block/head lookup below.
  std::vector<bool> requires_lookup(prepared.size(), true);
  std::map<std::string, std::vector<std::size_t>> watcher_segments;
  for (std::size_t index = 0; index < prepared.size(); ++index) {
    watcher_segments[prepared[index].watcher_id].push_back(index);
  }
  for (auto& [watcher_id, indices] : watcher_segments) {
    auto sequence = watcher_sequences.at(watcher_id);
    if (!sequence.has_value()) {
      continue;
    }
    std::ranges::sort(indices, {}, [&](std::size_t index) {
      return prepared[index].first_sequence;
    });
    auto frontier = *sequence;
    for (const auto index : indices) {
      const auto& item = prepared[index];
      if (item.first_sequence == 0 || item.last_sequence < item.first_sequence ||
          item.first_sequence <= frontier) {
        continue;
      }
      requires_lookup[index] = false;
      frontier = item.last_sequence;
    }
  }

  std::vector<std::optional<nlohmann::json>> stored(prepared.size() * 2U);
  std::vector<std::string> lookup_keys;
  std::vector<std::size_t> lookup_slots;
  lookup_keys.reserve(prepared.size() * 2U);
  lookup_slots.reserve(prepared.size() * 2U);
  for (std::size_t index = 0; index < prepared.size(); ++index) {
    const auto& item = prepared[index];
    if (!requires_lookup[index]) {
      continue;
    }
    // Keep idempotency durable in RocksDB instead of mirroring every historical
    // Sentinel segment ID in an unbounded process-local set. Replays and ranges
    // that cannot be proven new use this exact bounded read.
    lookup_keys.push_back("blocks:" + item.block.block_id);
    lookup_slots.push_back(index * 2U);
    lookup_keys.push_back("heads:" + item.block.block_id);
    lookup_slots.push_back(index * 2U + 1U);
  }
  auto looked_up = repository_->MultiGetJson(lookup_keys);
  for (std::size_t index = 0; index < looked_up.size(); ++index) {
    stored[lookup_slots[index]] = std::move(looked_up[index]);
  }
  nlohmann::json accepted = nlohmann::json::array();
  rocksdb::WriteBatch batch;
  auto sequence = LatestEventSequence();
  const auto initial_sequence = sequence;
  std::string previous_hash = EventChainHash(sequence);
  std::map<std::string, std::uint64_t> verified_watcher_sequences;
  for (std::size_t index = 0; index < prepared.size(); ++index) {
    auto& item = prepared[index];
    const auto& block = item.block;
    const auto& existing = stored[index * 2U];
    if (existing.has_value() &&
        existing->value("version_id", std::string{}) == block.version_id &&
        existing->value("content_hash", std::string{}) == block.content_hash) {
      if (item.first_sequence > 0 && item.last_sequence >= item.first_sequence) {
        auto& verified = verified_watcher_sequences[item.watcher_id];
        verified = std::max(verified, item.last_sequence);
      }
      accepted.push_back(nlohmann::json{
        {"segment_id", item.segment_id},
        {"block_id", block.block_id},
        {"event_sequence", sequence},
        {"idempotent", true},
      });
      continue;
    }

    const auto now = time(nullptr);
    const auto& old_head = stored[index * 2U + 1U];
    UpdateHeadImpl(
      block,
      old_head.has_value() ? old_head->value("created_at_utc", now) : now,
      old_head.has_value() ? old_head->value("updated_at_utc", now) : now,
      old_head.has_value() ? old_head->value("expires_at_utc", 0) : 0,
      false,
      0,
      &batch);
    batch.Delete("tombstones:blocks:" + block.block_id);
    batch.Put("blocks:" + block.block_id, item.serialized_block);
    const auto block_reference = nlohmann::json{{"block_id", block.block_id}}.dump();
    for (const auto& scope_id : block.scope_ids) {
      batch.Put("acl:" + scope_id + ":" + block.block_id, block_reference);
    }
    const auto block_sequence = AppendEventToBatch(
      batch,
      ++sequence,
      previous_hash,
      "block.created",
      {block.knowledge_id},
      {block.block_id},
      nlohmann::json{{"block_id", block.block_id}, {"knowledge_id", block.knowledge_id}},
      false);
    const auto head_sequence = AppendEventToBatch(
      batch,
      ++sequence,
      previous_hash,
      "head.updated",
      {block.knowledge_id},
      {block.block_id},
      nlohmann::json{{"knowledge_id", block.knowledge_id}, {"head_block_id", block.block_id}},
      false);
    accepted.push_back(nlohmann::json{
      {"segment_id", item.segment_id},
      {"block_id", block.block_id},
      {"event_sequence", head_sequence},
      {"block_event_sequence", block_sequence},
      {"head_event_sequence", head_sequence},
      {"idempotent", false},
    });
    if (item.first_sequence > 0 && item.last_sequence >= item.first_sequence) {
      auto& verified = verified_watcher_sequences[item.watcher_id];
      verified = std::max(verified, item.last_sequence);
    }
  }
  if (sequence != initial_sequence) {
    batch.Put("meta:latest_event_sequence", std::to_string(sequence));
    batch.Put("meta:lineage_verified_sequence", std::to_string(sequence));
  }
  for (const auto& [watcher_id, verified_sequence] : verified_watcher_sequences) {
    const auto persisted = watcher_sequences.at(watcher_id).value_or(0);
    if (verified_sequence > persisted) {
      batch.Put(
        KnowledgeStoreKeys::SentinelWatcherSequenceKey(watcher_id),
        nlohmann::json{
          {"schema", "knowledge.sentinel-watcher-sequence.v1"},
          {"watcher_id", watcher_id},
          {"last_sequence", verified_sequence},
        }.dump());
    }
  }
  if (batch.Count() > 0) {
    repository_->Write(batch, "write log segment batch");
  }
  const auto durable_probes =
    static_cast<std::size_t>(std::ranges::count(requires_lookup, true));
  return nlohmann::json{
    {"status", "accepted"},
    {"accepted", accepted},
    {"idempotency",
     nlohmann::json{
       {"durable_probes", durable_probes},
       {"sequence_fast_path_segments", prepared.size() - durable_probes},
     }},
  };
}

nlohmann::json KnowledgeStore::ReadBlockForUsing(const std::string& block_id) {
  std::lock_guard lock(mutation_mutex_);
  const auto response = ReadBlock(block_id);
  if (!read_only_ && response.contains("block") && response.value("status", "") != "deleted") {
    try {
      MarkAsUsedHeadImpl(response.at("block").value("knowledge_id", ""));
    } catch (const std::exception &) {
      // Usage accounting must not prevent a successful block read.
      std::cerr << "{\"level\":\"warn\",\"event\":\"knowledge_usage_update_"
                   "failed\"}\n";
    }
  }
  return response;
}

nlohmann::json KnowledgeStore::ReadBlock(const std::string& block_id) const {
  const auto block = repository_->GetJson("blocks:" + block_id);
  if (!block.has_value()) {
    return nlohmann::json{{"error", "not_found"}, {"message", "block not found"}};
  }
  if (IsDeletedRecord(*block)) {
    return nlohmann::json{{"status", "deleted"}, {"block", *block}};
  }

  return nlohmann::json{{"block", *block}};
}

nlohmann::json KnowledgeStore::ReadBlock(const std::string& block_id,
                                         const std::vector<std::string>& admitted_scopes) const {
  auto result = ReadBlock(block_id);
  if (result.contains("block") &&
      !naim::knowledge::ProtectedScopesAdmitted(
          result.at("block").value("scope_ids", nlohmann::json::array()), admitted_scopes)) {
    return nlohmann::json{{"error", "not_found"}, {"message", "block not found"}};
  }
  return result;
}

nlohmann::json KnowledgeStore::ResolveHead(const std::string& knowledge_id,
                                           const std::vector<std::string>& admitted_scopes) const {
  auto result = ResolveHead(knowledge_id);
  const auto& head = result.at("head");
  if (head.is_object()) {
    const auto block = repository_->GetJson("blocks:" + head.value("head_block_id", std::string{}));
    if (block.has_value() &&
        !naim::knowledge::ProtectedScopesAdmitted(
            block->value("scope_ids", nlohmann::json::array()), admitted_scopes)) {
      return nlohmann::json{{"head", nullptr}};
    }
  }
  return result;
}

std::vector<std::string> KnowledgeStore::AdmittedScopes(const nlohmann::json& payload) {
  std::vector<std::string> scopes;
  for (const auto& scope : JsonStringArray(payload.value(kAdmittedScopesField, nlohmann::json::array()))) {
    if (naim::knowledge::IsProtectedKnowledgeScope(scope)) scopes.push_back(scope);
  }
  return scopes;
}

void KnowledgeStore::RestrictProtectedScopes(nlohmann::json& payload) {
  if (!payload.is_object()) return;
  const auto admitted = AdmittedScopes(payload);
  const auto allowed = [&](const nlohmann::json& scope) {
    return !scope.is_string() ||
           !naim::knowledge::IsProtectedKnowledgeScope(scope.get_ref<const std::string&>()) ||
           std::find(admitted.begin(), admitted.end(), scope.get_ref<const std::string&>()) !=
               admitted.end();
  };
  if (auto it = payload.find("scope_ids"); it != payload.end() && it->is_array()) {
    nlohmann::json kept = nlohmann::json::array();
    for (const auto& scope : *it) {
      if (allowed(scope)) kept.push_back(scope);
    }
    *it = std::move(kept);
  }
  for (const auto* field : {"scope_id", "owner_scope"}) {
    if (auto it = payload.find(field); it != payload.end() && !allowed(*it)) payload.erase(it);
  }
}

nlohmann::json KnowledgeStore::AdmittedAccess(const std::vector<std::string>& admitted_scopes) {
  nlohmann::json access = nlohmann::json::object();
  nlohmann::json subjects = nlohmann::json::array();
  for (const auto& scope : admitted_scopes) {
    if (scope.starts_with("owner:")) {
      access["owner_scope"] = scope;
    } else if (naim::knowledge::IsProtectedKnowledgeScope(scope)) {
      subjects.push_back(scope);
    }
  }
  if (!subjects.empty()) access["scope_ids"] = subjects;
  return access;
}

nlohmann::json KnowledgeStore::ResolveHead(const std::string& knowledge_id) const {
  const auto head = repository_->GetJson("heads:" + knowledge_id);
  if (head.has_value()) {
    const std::string block_id = head->value("head_block_id", std::string{});
    const auto block = block_id.empty() ? std::optional<nlohmann::json>{}
                                        : repository_->GetJson("blocks:" + block_id);
    if (!block.has_value() || IsDeletedRecord(*block)) {
      return nlohmann::json{{"head", nullptr}};
    }
  }
  return nlohmann::json{{"head", head.has_value() ? *head : nlohmann::json(nullptr)}};
}

nlohmann::json KnowledgeStore::UpdateHead(
  const std::string& knowledge_id,
  const nlohmann::json& payload,
  bool force_update_usage_time) {
  const std::lock_guard lock(mutation_mutex_);
  const std::string head_block_id = payload.value("head_block_id", std::string{});
  if (head_block_id.empty()) {
    throw std::runtime_error("head_block_id is required");
  }
  if (!PrivateRecordGuard(*repository_, payload).AdmitHead(knowledge_id, head_block_id)) {
    return Refused();
  }
  const auto block_payload = ReadBlock(head_block_id);
  if (block_payload.contains("error") ||
      block_payload.value("status", std::string{}) == "deleted") {
    throw std::runtime_error("head block does not exist");
  }

  const auto block = block_payload.at("block");
  if (block.value("knowledge_id", "") != knowledge_id)
    throw std::invalid_argument(
        "head block belongs to a different knowledge object");

  auto old_header = repository_->GetJson("heads:" + knowledge_id);
  time_t current_time = time(0);

  auto head = UpdateHeadImpl(naim::knowledge::KnowledgeJsonCodec::BlockFromJson(block),
                             (old_header.has_value() && !force_update_usage_time)?
                               old_header->value("created_at_utc", current_time):
                               payload.value("created_at_utc", current_time),
                             (old_header.has_value() && !force_update_usage_time)?
                               old_header->value("updated_at_utc", current_time):
                               payload.value("updated_at_utc", current_time),
                             (old_header.has_value() && !force_update_usage_time)?
                               old_header->value("expires_at_utc", 0):
                               payload.value("expires_at_utc", 0),
                             payload.value("prune_flag", false),
                             payload.value("obsolescence_index", 0.0));

  const auto sequence = AppendEvent(
    "head.updated",
    {knowledge_id},
    {head_block_id},
    nlohmann::json{{"knowledge_id", knowledge_id}, {"head_block_id", head_block_id}});
  return nlohmann::json{{"head", naim::knowledge::KnowledgeJsonCodec::ToJson(head)}, {"event_sequence", sequence}};
}

template <typename T>
size_t get_data_bytes(const std::basic_string<T>& str) {
  return str.size() * sizeof(T);
}

naim::knowledge::KnowledgeHead KnowledgeStore::UpdateHeadImpl(const knowledge::KnowledgeBlock &block,
                                                              int created_at_utc,
                                                              int updated_at_utc,
                                                              int expires_at_utc,
                                                              bool prune_flag,
                                                              double obsolescence_index,
                                                              rocksdb::WriteBatchBase* batch,
                                                              rocksdb::WriteBatchWithIndex* pending) {


  naim::knowledge::KnowledgeHead head;
  head.knowledge_id = block.knowledge_id;
  head.head_block_id = block.block_id;
  head.version_id = block.version_id;
  head.updated_at = UtcNow();
  head.event_id = NewId("evt");
  head.content_hash = block.content_hash;

  head.expires_at_utc = expires_at_utc;
  head.created_at_utc = created_at_utc;

  // note the updated_at_utc shold increment only after usable reading of the data.
  // for example ML get this block, and mark data as usable. or jost read.
  head.updated_at_utc = updated_at_utc;
  head.size = get_data_bytes(block.body);
  head.prune_flag = prune_flag;
  head.obsolescence_index = obsolescence_index;

  const auto head_json = naim::knowledge::KnowledgeJsonCodec::ToJson(head);
  if (batch != nullptr) {
    batch->Put("heads:" + block.knowledge_id, head_json.dump());
    if (index_links_)
      index_links_->UpdateSource(
          *batch, naim::knowledge::KnowledgeJsonCodec::ToJson(block), pending);
  } else {
    rocksdb::WriteBatch update;
    update.Put("heads:" + block.knowledge_id, head_json.dump());
    if (index_links_)
      index_links_->UpdateSource(
          update, naim::knowledge::KnowledgeJsonCodec::ToJson(block));
    repository_->Write(update, "update knowledge head and index links");
  }
  return head;

}

nlohmann::json KnowledgeStore::WriteRelation(const nlohmann::json& payload) {
  std::lock_guard lock(mutation_mutex_);
  const auto record =
      ClientSyncPlaneWriteGuard(*repository_, payload).AdmitWrite("kv_relation", payload);
  return record.has_value() ? WriteRelationWithAccess(*record, nullptr) : Refused();
}

nlohmann::json KnowledgeStore::PlaneLimit(const nlohmann::json& request) {
  const auto limit = request.find("plane_only");
  if (limit == request.end() || *limit != true) {
    return nlohmann::json::object();
  }
  return {{"plane_only", true},
          {"selected_knowledge_ids",
           request.value("selected_knowledge_ids", nlohmann::json::array())}};
}

nlohmann::json KnowledgeStore::Refused() {
  return {{"error", ClientSyncPlaneWriteGuard::kRefused},
          {"message", "the plane cannot change this record"}};
}

nlohmann::json KnowledgeStore::WriteRelationWithAccess(const nlohmann::json& payload,
    const naim::knowledge::ClientSyncAccessContext* access,
    rocksdb::WriteBatchWithIndex* pending) {
  std::lock_guard lock(mutation_mutex_);
  if (access != nullptr) naim::knowledge::ClientSyncAccessCodec{}.Validate(*access);
  auto relation = naim::knowledge::KnowledgeJsonCodec::RelationFromJson(payload);
  if (relation.relation_id.empty()) {
    relation.relation_id = NewId("rel");
  }
  if (relation.from_block_id.empty() || relation.to_block_id.empty()) {
    throw std::runtime_error("from_block_id and to_block_id are required");
  }
  if (relation.created_at.empty()) {
    relation.created_at = UtcNow();
  }
  if (relation.created_by.empty()) {
    relation.created_by = "naim-knowledged";
  }
  const std::string primary_key = "relations:" + relation.relation_id;
  const auto previous_key = repository_->GetRaw(primary_key, pending);
  if (previous_key.has_value() && access == nullptr) {
    throw std::runtime_error("relation_id already exists");
  }
  if (access != nullptr) relation.scope_ids = {access->owner_scope};
  const auto relation_json = naim::knowledge::KnowledgeJsonCodec::ToJson(relation);
  if (access != nullptr && !ClientSyncRelationVisible(relation_json, *access)) {
    throw naim::knowledge::ClientSyncAccessDenied();
  }
  const std::string outgoing_key =
    "edges_out:" + relation.from_block_id + ":" + relation.type + ":" +
    relation.to_block_id + ":" + relation.relation_id;
  rocksdb::WriteBatch local_batch;
  rocksdb::WriteBatchBase& batch = pending
      ? static_cast<rocksdb::WriteBatchBase&>(*pending) : local_batch;
  if (previous_key.has_value()) {
    const auto previous = repository_->GetJson(*previous_key, pending);
    if (!previous.has_value() ||
        previous->value("scope_ids", nlohmann::json::array()) !=
            nlohmann::json::array({access->owner_scope})) {
      throw naim::knowledge::ClientSyncAccessDenied();
    }
    batch.Delete(*previous_key);
    batch.Delete("edges_in:" + previous->at("to_block_id").get<std::string>() + ":" +
        previous->at("type").get<std::string>() + ":" +
        previous->at("from_block_id").get<std::string>() + ":" + relation.relation_id);
  }
  batch.Put(outgoing_key, relation_json.dump());
  batch.Put(
    "edges_in:" + relation.to_block_id + ":" + relation.type + ":" + relation.from_block_id +
      ":" + relation.relation_id,
    relation_json.dump());
  batch.Delete("tombstones:relations:" + relation.relation_id);
  batch.Put(primary_key, outgoing_key);
  if (access != nullptr) IndexClientSyncRelationWrite(batch, relation_json, payload, *access);
  const auto sequence = LatestEventSequence(pending) + 1;
  auto previous_hash = EventChainHash(sequence - 1, pending);
  AppendEventToBatch(batch, sequence, previous_hash,
    previous_key.has_value() ? "relation.updated" : "relation.created", {},
    {relation.from_block_id, relation.to_block_id},
    nlohmann::json{{"relation_id", relation.relation_id}});
  if (!pending) {
    repository_->Write(local_batch, "write relation");
  }
  return nlohmann::json{{"relation", relation_json}, {"event_sequence", sequence}};
}

nlohmann::json KnowledgeStore::DeleteRelation(
  const std::string& relation_id,
  const nlohmann::json& payload) {
  std::lock_guard lock(mutation_mutex_);
  if (relation_id.empty()) {
    throw std::runtime_error("relation_id is required");
  }
  if (!ClientSyncPlaneWriteGuard(*repository_, payload).AdmitDelete("kv_relation", relation_id)) {
    return Refused();
  }

  const std::string primary_key = "relations:" + relation_id;
  const auto outgoing_key = repository_->GetRaw(primary_key);
  if (!outgoing_key.has_value()) {
    return nlohmann::json{{"error", "not_found"}, {"message", "relation not found"}};
  }
  const auto relation = repository_->GetJson(*outgoing_key);
  if (!relation.has_value()) {
    throw std::runtime_error("relation primary index points to a missing record");
  }

  rocksdb::WriteBatch batch;
  const std::string from = relation->value("from_block_id", std::string{});
  const std::string to = relation->value("to_block_id", std::string{});
  const std::string type = relation->value("type", std::string{});
  batch.Delete(*outgoing_key);
  batch.Delete("edges_in:" + to + ":" + type + ":" + from + ":" + relation_id);
  batch.Delete(primary_key);
  auto tombstone = *relation;
  tombstone["deleted"] = true;
  tombstone["deleted_at"] = UtcNow();
  tombstone["delete_event_id"] = NewId("evt");
  tombstone["deleted_by"] = payload.value("deleted_by", std::string("naim-knowledged"));
  tombstone["delete_reason"] = payload.value("reason", std::string{});
  batch.Put("tombstones:relations:" + relation_id, tombstone.dump());
  IndexClientSyncRelationDeletion(batch, tombstone);

  repository_->Write(batch, "delete knowledge relation");
  const auto sequence = AppendEvent(
    "relation.deleted",
    {},
    {},
    nlohmann::json{{"relation_id", relation_id}, {"reason", payload.value("reason", std::string{})}});
  return nlohmann::json{
                        {"status", "deleted"},
                        {"relation_id", relation_id},
                        {"relations", nlohmann::json::array({tombstone})},
                        {"event_sequence", sequence},
                        };
}

nlohmann::json KnowledgeStore::DeleteBlock(
  const std::string& block_id,
  const nlohmann::json& payload) {
  std::lock_guard lock(mutation_mutex_);
  if (!ClientSyncPlaneWriteGuard(*repository_, payload).AdmitDelete("kv_block", block_id)) {
    return Refused();
  }
  const auto current = repository_->GetJson("blocks:" + block_id);
  if (!current.has_value()) {
    return nlohmann::json{{"error", "not_found"}, {"message", "block not found"}};
  }

  auto block = *current;
  const std::string knowledge_id = block.value("knowledge_id", std::string{});
  block["deleted"] = true;
  block["status"] = "deleted";
  block["deleted_at"] = UtcNow();
  block["deleted_by"] = payload.value("deleted_by", std::string("naim-knowledged"));
  block["delete_reason"] = payload.value("reason", std::string{});

  rocksdb::WriteBatch batch;
  RemoveInteractionBlockIndex(batch, block);
  if (index_links_)
    index_links_->RemoveSource(batch, block);
  batch.Put("blocks:" + block_id, block.dump());
  batch.Put("tombstones:blocks:" + block_id, block.dump());
  IndexClientSyncBlockDeletion(batch, block);
  for (const auto& term : KnowledgeTextProcessor::TermsForBlock(block)) {
    batch.Delete("terms:" + term + ":" + block_id);
  }
  for (const auto& scope_id : block.value("scope_ids", nlohmann::json::array())) {
    if (scope_id.is_string()) {
      batch.Delete("acl:" + scope_id.get<std::string>() + ":" + block_id);
    }
  }
  const auto tombstone_relation = [&](const std::string& key, const nlohmann::json& relation) {
    const std::string from = relation.value("from_block_id", std::string{});
    const std::string to = relation.value("to_block_id", std::string{});
    const std::string type = relation.value("type", std::string{});
    const std::string relation_id = relation.value("relation_id", std::string{});
    batch.Delete(key);
    batch.Delete("edges_out:" + from + ":" + type + ":" + to + ":" + relation_id);
    batch.Delete("edges_in:" + to + ":" + type + ":" + from + ":" + relation_id);
    batch.Delete("relations:" + relation_id);
    auto tombstone = relation;
    tombstone["deleted"] = true;
    tombstone["deleted_at"] = block["deleted_at"];
    tombstone["delete_event_id"] = NewId("evt");
    tombstone["deleted_by"] = block["deleted_by"];
    tombstone["delete_reason"] = "endpoint block deleted";
    batch.Put("tombstones:relations:" + relation_id, tombstone.dump());
    IndexClientSyncRelationDeletion(batch, tombstone);
  };
  // An id can have a colon: the rows of the block "a:b" start with "a:" too.
  for (const auto& [key, relation] : repository_->ScanJson("edges_out:" + block_id + ":")) {
    if (relation.value("from_block_id", std::string{}) == block_id) {
      tombstone_relation(key, relation);
    }
  }
  for (const auto& [key, relation] : repository_->ScanJson("edges_in:" + block_id + ":")) {
    if (relation.value("to_block_id", std::string{}) == block_id) {
      tombstone_relation(key, relation);
    }
  }
  // The head can be another block of the same knowledge object.
  if (const auto head = repository_->GetJson("heads:" + knowledge_id);
      head.has_value() && head->value("head_block_id", std::string{}) == block_id) {
    batch.Delete("heads:" + knowledge_id);
  }
  repository_->Write(batch, "delete knowledge block");
  const auto sequence = AppendEvent(
    "block.deleted",
    knowledge_id.empty() ? std::vector<std::string>{} : std::vector<std::string>{knowledge_id},
    {block_id},
    nlohmann::json{{"block_id", block_id}, {"knowledge_id", knowledge_id}, {"reason", payload.value("reason", std::string{})}});
  return nlohmann::json{
                        {"status", "deleted"},
                        {"block_id", block_id},
                        {"knowledge_id", knowledge_id},
                        {"event_sequence", sequence},
                        };
}

nlohmann::json KnowledgeStore::PurgeBlocks(const nlohmann::json& payload) {
  std::lock_guard lock(mutation_mutex_);
  const auto block_ids = payload.value("block_ids", nlohmann::json::array());
  if (!block_ids.is_array() || block_ids.empty() || block_ids.size() > 100) {
    throw std::runtime_error("block_ids must contain between 1 and 100 entries");
  }
  std::set<std::string> unique_ids;
  for (const auto& item : block_ids) {
    if (!item.is_string()) {
      throw std::runtime_error("every block_id must be a string");
    }
    const auto id = item.get<std::string>();
    if (id.empty() || id.size() > 512 ||
        std::ranges::any_of(id, [](unsigned char value) { return value < 0x20 || value == 0x7f; })) {
      throw std::runtime_error("block_id contains unsupported characters");
    }
    if (!unique_ids.insert(id).second) {
      throw std::runtime_error("block_ids must be unique");
    }
  }
  // One closed block refuses the whole batch, so the caller sees no partial purge.
  const PrivateRecordGuard private_guard(*repository_, payload);
  if (!std::ranges::all_of(unique_ids,
                           [&](const auto& id) { return private_guard.AdmitPurge(id); })) {
    return Refused();
  }

  const auto purged_at = UtcNow();
  const auto reason = payload.value("reason", std::string("retention"));
  const auto purged_by = payload.value("purged_by", std::string("naim-knowledged"));
  const auto valid_metadata = [](const std::string& value) {
    return value.size() <= 128 &&
           std::ranges::none_of(value,
                                [](unsigned char item) { return item < 0x20 || item == 0x7f; });
  };
  if (!valid_metadata(reason) || !valid_metadata(purged_by)) {
    throw std::runtime_error("purge metadata contains unsupported characters or is too long");
  }
  nlohmann::json purged = nlohmann::json::array();
  nlohmann::json already_absent = nlohmann::json::array();
  rocksdb::WriteBatch batch;
  std::vector<std::string> knowledge_ids;

  const auto remove_relation = [&](const std::string& key, const nlohmann::json& relation) {
    const auto from = relation.value("from_block_id", std::string{});
    const auto to = relation.value("to_block_id", std::string{});
    const auto type = relation.value("type", std::string{});
    const auto relation_id = relation.value("relation_id", std::string{});
    batch.Delete(key);
    if (!relation_id.empty()) {
      batch.Delete("relations:" + relation_id);
      batch.Delete("tombstones:relations:" + relation_id);
      batch.Delete("edges_out:" + from + ":" + type + ":" + to + ":" + relation_id);
      batch.Delete("edges_in:" + to + ":" + type + ":" + from + ":" + relation_id);
    }
  };

  for (const auto& block_id : unique_ids) {
    const auto current = repository_->GetJson("blocks:" + block_id);
    const auto previous_purge = repository_->GetJson("tombstones:purged-blocks:" + block_id);
    if (!current.has_value()) {
      already_absent.push_back(block_id);
      if (!previous_purge.has_value()) {
        batch.Put("tombstones:purged-blocks:" + block_id,
                  nlohmann::json{{"block_id", block_id},
                                 {"purged_at", purged_at},
                                 {"purged_by", purged_by},
                                 {"reason", reason}}
                      .dump());
      }
      continue;
    }
    const auto knowledge_id = current->value("knowledge_id", std::string{});
    if (!knowledge_id.empty()) {
      knowledge_ids.push_back(knowledge_id);
      if (const auto head = repository_->GetJson("heads:" + knowledge_id);
          head && head->value("head_block_id", std::string{}) == block_id) {
        batch.Delete("heads:" + knowledge_id);
      }
    }
    for (const auto& term : KnowledgeTextProcessor::TermsForBlock(*current)) {
      batch.Delete("terms:" + term + ":" + block_id);
    }
    RemoveInteractionBlockIndex(batch, *current);
    if (index_links_)
      index_links_->RemoveSource(batch, *current);
    for (const auto& scope_id : current->value("scope_ids", nlohmann::json::array())) {
      if (scope_id.is_string()) {
        batch.Delete("acl:" + scope_id.get<std::string>() + ":" + block_id);
      }
    }
    // An id can have a colon: the rows of the block "a:b" start with "a:" too.
    for (const auto& [key, relation] : repository_->ScanJson("edges_out:" + block_id + ":")) {
      if (relation.value("from_block_id", std::string{}) == block_id) {
        remove_relation(key, relation);
      }
    }
    for (const auto& [key, relation] : repository_->ScanJson("edges_in:" + block_id + ":")) {
      if (relation.value("to_block_id", std::string{}) == block_id) {
        remove_relation(key, relation);
      }
    }
    batch.Delete("blocks:" + block_id);
    batch.Delete("tombstones:blocks:" + block_id);
    batch.Put("tombstones:purged-blocks:" + block_id,
              nlohmann::json{{"block_id", block_id},
                             {"purged_at", purged_at},
                             {"purged_by", purged_by},
                             {"reason", reason}}
                  .dump());
    purged.push_back(block_id);
  }

  if (batch.Count() > 0) {
    repository_->Write(batch, "purge knowledge block batch");
  }
  const auto sequence = AppendEvent(
      "block.purged", knowledge_ids, std::vector<std::string>(unique_ids.begin(), unique_ids.end()),
      nlohmann::json{{"requested", unique_ids.size()},
                     {"purged", purged.size()},
                     {"already_absent", already_absent.size()},
                     {"reason", reason}});
  return nlohmann::json{{"schema", "knowledge.block-purge.v1"},
                        {"status", "completed"},
                        {"requested", unique_ids.size()},
                        {"purged", purged},
                        {"already_absent", already_absent},
                        {"event_sequence", sequence}};
}

nlohmann::json KnowledgeStore::PurgeBlocksByPrefix(const nlohmann::json& payload) {
  // With `plane_only`, the blocks that the plane cannot delete stay. The cursor
  // is encrypted then, because the last row of a page can be such a block.
  const ClientSyncPlaneFilter plane_filter(*repository_, payload);
  const ClientSyncPlaneWriteGuard write_guard(*repository_, payload);
  std::unique_lock lock(mutation_mutex_, std::defer_lock);
  if (write_guard.active()) {
    lock.lock();
  }
  const auto block_id_prefix = payload.value("block_id_prefix", std::string{});
  auto start_after = payload.value("start_after", std::string{});
  if (write_guard.active()) {
    start_after = ClientSyncDecodeCursor(start_after, plane_filter.CursorScope(), "purge")
                      .value("after", std::string{});
  }
  const auto version_id_before = payload.value("version_id_before", std::string{});
  const auto limit = std::clamp<std::size_t>(
      payload.value("limit", std::size_t{500}), 1, 1000);
  const auto valid_identifier = [](const std::string& value) {
    return !value.empty() && value.size() <= 512 &&
           std::ranges::none_of(value, [](unsigned char item) {
             return item < 0x20 || item == 0x7f;
           });
  };
  if (!valid_identifier(block_id_prefix)) {
    throw std::runtime_error("block_id_prefix is required and must be a safe identifier");
  }
  if (!start_after.empty() && !valid_identifier(start_after)) {
    throw std::runtime_error("start_after must be a safe block id");
  }
  if (!version_id_before.empty() && !valid_identifier(version_id_before)) {
    throw std::runtime_error("version_id_before must be a safe version id");
  }

  const std::string storage_prefix = "blocks:" + block_id_prefix;
  const std::string storage_cursor =
      start_after.empty() ? std::string{} : "blocks:" + start_after;
  const auto rows = repository_->ScanJsonPage(storage_prefix, storage_cursor, limit);
  std::size_t processed_count = 0;
  std::size_t purged_count = 0;
  std::size_t already_absent_count = 0;
  for (std::size_t offset = 0; offset < rows.size(); offset += 100) {
    nlohmann::json block_ids = nlohmann::json::array();
    const auto end = std::min(rows.size(), offset + 100);
    for (std::size_t index = offset; index < end; ++index) {
      const auto id = rows[index].first.substr(std::string("blocks:").size());
      if (!write_guard.AdmitDelete("kv_block", id)) {
        continue;
      }
      ++processed_count;
      const auto version_id = rows[index].second.value("version_id", std::string{});
      if (!version_id_before.empty() &&
          (version_id.empty() || version_id >= version_id_before)) {
        continue;
      }
      block_ids.push_back(id);
    }
    if (block_ids.empty()) {
      continue;
    }
    const auto result = PurgeBlocks(nlohmann::json{
      {"block_ids", std::move(block_ids)},
      {"reason", payload.value("reason", std::string("retention"))},
      {"purged_by", payload.value("purged_by", std::string("naim-maintenance"))},
    });
    purged_count += result.value("purged", nlohmann::json::array()).size();
    already_absent_count += result.value("already_absent", nlohmann::json::array()).size();
  }
  auto next_cursor = rows.empty()
      ? std::string{}
      : rows.back().first.substr(std::string("blocks:").size());
  if (write_guard.active() && !next_cursor.empty()) {
    next_cursor =
        ClientSyncEncodeCursor({{"after", next_cursor}}, plane_filter.CursorScope(), "purge");
  }
  return nlohmann::json{
    {"schema", "knowledge.block-prefix-purge.v1"},
    {"status", "completed"},
    {"block_id_prefix", block_id_prefix},
    {"version_id_before", version_id_before},
    {"processed", processed_count},
    {"purged", purged_count},
    {"already_absent", already_absent_count},
    {"next_cursor", next_cursor},
    {"complete", rows.size() < limit},
  };
}

nlohmann::json KnowledgeStore::DeleteSource(
  const std::string& source_ref,
  const nlohmann::json& payload) {
  std::lock_guard lock(mutation_mutex_);
  if (source_ref.empty()) {
    throw std::runtime_error("source id is required");
  }

  std::optional<std::string> source_key;
  std::optional<nlohmann::json> source_record;
  const auto select_source = [&](const std::string& candidate_key) {
    if (candidate_key.empty()) {
      return false;
    }
    const auto candidate = repository_->GetJson("sources:" + candidate_key);
    if (!candidate.has_value()) {
      return false;
    }
    source_key = candidate_key;
    source_record = *candidate;
    return true;
  };
  if (!select_source(source_ref)) {
    if (const auto by_block = repository_->GetRaw("source_by_block:" + source_ref);
        by_block.has_value()) {
      select_source(*by_block);
    }
  }
  if (!source_record.has_value()) {
    const auto reference_rows = repository_->ScanRawPage(
      "source_by_ref:" + naim::ComputeSha256Hex(source_ref) + ":", "", 16);
    for (const auto& row : reference_rows) {
      const auto& candidate_key = row.second;
      if (select_source(candidate_key) &&
          source_record->value("source_ref", std::string{}) == source_ref) {
        break;
      }
      source_key.reset();
      source_record.reset();
    }
  }
  if (!source_key.has_value() || !source_record.has_value()) {
    return nlohmann::json{{"error", "not_found"}, {"message", "source not found"}};
  }

  const std::string block_id = source_record->value("block_id", std::string{});
  auto block_result = block_id.empty()
                        ? nlohmann::json{{"status", "not_applicable"}}
                        : DeleteBlock(block_id, payload);
  if (block_result.value("error", std::string{}) == ClientSyncPlaneWriteGuard::kRefused) {
    return block_result;
  }

  rocksdb::WriteBatch batch;
  batch.Delete("sources:" + *source_key);
  const auto content_hash = source_record->value("content_hash", std::string{});
  if (!content_hash.empty()) {
    batch.Delete("source_hash:" + content_hash + ":" + *source_key);
  }
  if (!block_id.empty()) {
    batch.Delete("source_by_block:" + block_id);
  }
  const auto canonical_ref = source_record->value("source_ref", std::string{});
  if (!canonical_ref.empty()) {
    batch.Delete("source_by_ref:" + naim::ComputeSha256Hex(canonical_ref) + ":" + *source_key);
  }
  auto tombstone = *source_record;
  tombstone["deleted"] = true;
  tombstone["deleted_at"] = UtcNow();
  tombstone["deleted_by"] = payload.value("deleted_by", std::string("naim-knowledged"));
  tombstone["delete_reason"] = payload.value("reason", std::string{});
  batch.Put("tombstones:sources:" + *source_key, tombstone.dump());
  repository_->Write(batch, "delete knowledge source");
  const auto sequence = AppendEvent(
    "source.deleted",
    {},
    block_id.empty() ? std::vector<std::string>{} : std::vector<std::string>{block_id},
    nlohmann::json{{"source_key", *source_key}, {"block_id", block_id}, {"reason", payload.value("reason", std::string{})}});
  return nlohmann::json{
                        {"status", "deleted"},
                        {"source_key", *source_key},
                        {"source_block_id", block_id},
                        {"block_delete", block_result},
                        {"event_sequence", sequence},
                        };
}

nlohmann::json KnowledgeStore::Cleanup(const nlohmann::json& payload) {
  std::lock_guard lock(mutation_mutex_);
  const bool apply = payload.value("apply", false);
  const auto limit = std::clamp<std::size_t>(
      payload.value("limit", std::size_t{500}), 1, 1000);
  const auto block_start_after = payload.value("block_start_after", std::string{});
  const auto source_start_after = payload.value("source_start_after", std::string{});
  const auto relation_start_after = payload.value("relation_start_after", std::string{});
  const auto source_record_start_after = payload.value("source_record_start_after", std::string{});
  const auto obsolete_chunk_start_after = payload.value("obsolete_chunk_start_after", std::string{});
  const auto obsolete_claim_start_after = payload.value("obsolete_claim_start_after", std::string{});
  std::size_t purged_blocks = 0;
  std::size_t purged_relations = 0;
  std::size_t purged_sources = 0;
  std::size_t purged_index_keys = 0;
  std::size_t migrated_source_records = 0;
  std::size_t removed_obsolete_chunks = 0;
  std::size_t removed_obsolete_claims = 0;
  rocksdb::WriteBatch batch;
  const auto flush_batch = [&](const std::string& action) {
    if (apply && batch.Count() > 0) {
      repository_->Write(batch, action);
      batch.Clear();
    }
  };

  const auto block_tombstones = repository_->ScanJsonPage(
      "tombstones:blocks:", block_start_after, limit);
  for (const auto& [key, block] : block_tombstones) {
    const std::string block_id = block.value(
        "block_id", key.substr(std::string("tombstones:blocks:").size()));
    const auto current = repository_->GetJson("blocks:" + block_id);
    if (current && !IsDeletedRecord(*current)) {
      if (apply) {
        batch.Delete(key);
        flush_batch("clear stale block tombstone");
      }
      continue;
    }
    const auto terms = KnowledgeTextProcessor::TermsForBlock(block);
    purged_index_keys += terms.size();
    std::vector<std::string> scopes;
    for (const auto& scope_id : block.value("scope_ids", nlohmann::json::array())) {
      if (scope_id.is_string()) {
        scopes.push_back(scope_id.get<std::string>());
      }
    }
    purged_index_keys += scopes.size();
    const auto knowledge_id = block.value("knowledge_id", std::string{});
    const auto head = knowledge_id.empty()
        ? std::optional<nlohmann::json>{}
        : repository_->GetJson("heads:" + knowledge_id);
    const bool owns_head = head && head->value("head_block_id", std::string{}) == block_id;
    if (owns_head) {
      ++purged_index_keys;
    }
    if (apply) {
      batch.Delete("blocks:" + block_id);
      batch.Delete(key);
      RemoveInteractionBlockIndex(batch, block);
      if (index_links_)
        index_links_->RemoveSource(batch, block);
      for (const auto& term : terms) {
        batch.Delete("terms:" + term + ":" + block_id);
      }
      for (const auto& scope_id : scopes) {
        batch.Delete("acl:" + scope_id + ":" + block_id);
      }
      if (owns_head) {
        batch.Delete("heads:" + knowledge_id);
      }
      flush_batch("cleanup block tombstone");
    }
    ++purged_blocks;
  }

  const auto source_tombstones = repository_->ScanJsonPage(
      "tombstones:sources:", source_start_after, limit);
  for (const auto& [key, source] : source_tombstones) {
    const std::string source_key = source.value(
        "source_key", key.substr(std::string("tombstones:sources:").size()));
    const auto current = repository_->GetJson("sources:" + source_key);
    if (current && !IsDeletedRecord(*current)) {
      if (apply) {
        batch.Delete(key);
        flush_batch("clear stale source tombstone");
      }
      continue;
    }
    const auto content_hash = source.value("content_hash", std::string{});
    const auto block_id = source.value("block_id", std::string{});
    const auto canonical_ref = source.value("source_ref", std::string{});
    if (!content_hash.empty()) {
      ++purged_index_keys;
    }
    if (!block_id.empty()) {
      ++purged_index_keys;
    }
    if (!canonical_ref.empty()) {
      ++purged_index_keys;
    }
    if (apply) {
      batch.Delete("sources:" + source_key);
      if (!content_hash.empty()) {
        batch.Delete("source_hash:" + content_hash + ":" + source_key);
      }
      if (!block_id.empty()) {
        batch.Delete("source_by_block:" + block_id);
      }
      if (!canonical_ref.empty()) {
        batch.Delete(
          "source_by_ref:" + naim::ComputeSha256Hex(canonical_ref) + ":" + source_key);
      }
      batch.Delete(key);
      flush_batch("cleanup source tombstone");
    }
    ++purged_sources;
  }

  const auto relation_tombstones = repository_->ScanJsonPage(
      "tombstones:relations:", relation_start_after, limit);
  for (const auto& [key, relation] : relation_tombstones) {
    const std::string relation_id = relation.value(
        "relation_id", key.substr(std::string("tombstones:relations:").size()));
    const auto current_key = repository_->GetRaw("relations:" + relation_id);
    const auto current = current_key ? repository_->GetJson(*current_key) : std::nullopt;
    if (current && !IsDeletedRecord(*current)) {
      if (apply) {
        batch.Delete(key);
        flush_batch("clear stale relation tombstone");
      }
      continue;
    }
    const std::string from = relation.value("from_block_id", std::string{});
    const std::string to = relation.value("to_block_id", std::string{});
    const std::string type = relation.value("type", std::string{});
    if (apply) {
      batch.Delete("relations:" + relation_id);
      batch.Delete("edges_out:" + from + ":" + type + ":" + to + ":" + relation_id);
      batch.Delete("edges_in:" + to + ":" + type + ":" + from + ":" + relation_id);
      batch.Delete(key);
      flush_batch("cleanup relation tombstone");
    }
    ++purged_relations;
  }

  const auto source_records = repository_->ScanJsonPage(
      "sources:", source_record_start_after, limit);
  for (const auto& [key, source] : source_records) {
    const auto source_key = source.value(
        "source_key", key.substr(std::string("sources:").size()));
    if (source_key.empty()) {
      continue;
    }
    bool migrated = false;
    const auto content_hash = source.value("content_hash", std::string{});
    if (!content_hash.empty()) {
      const auto hash_key = "source_hash:" + content_hash + ":" + source_key;
      if (repository_->GetRaw(hash_key) != std::optional<std::string>(source_key)) {
        migrated = true;
        if (apply) {
          batch.Put(hash_key, source_key);
        }
      }
    }
    const auto block_id = source.value("block_id", std::string{});
    if (!block_id.empty()) {
      const auto block_key = "source_by_block:" + block_id;
      if (repository_->GetRaw(block_key) != std::optional<std::string>(source_key)) {
        migrated = true;
        if (apply) {
          batch.Put(block_key, source_key);
        }
      }
    }
    const auto canonical_ref = source.value("source_ref", std::string{});
    if (!canonical_ref.empty()) {
      const auto ref_key =
          "source_by_ref:" + naim::ComputeSha256Hex(canonical_ref) + ":" + source_key;
      if (repository_->GetRaw(ref_key) != std::optional<std::string>(source_key)) {
        migrated = true;
        if (apply) {
          batch.Put(ref_key, source_key);
        }
      }
    }
    if (migrated) {
      ++migrated_source_records;
    }
  }
  flush_batch("migrate source indexes");

  const auto obsolete_chunks = repository_->ScanRawPage(
      "source_chunks:", obsolete_chunk_start_after, limit);
  removed_obsolete_chunks = obsolete_chunks.size();
  if (apply) {
    for (const auto& row : obsolete_chunks) {
      batch.Delete(row.first);
    }
    flush_batch("remove obsolete source chunks");
  }
  const auto obsolete_claims = repository_->ScanRawPage(
      "source_claims:", obsolete_claim_start_after, limit);
  removed_obsolete_claims = obsolete_claims.size();
  if (apply) {
    for (const auto& row : obsolete_claims) {
      batch.Delete(row.first);
    }
    flush_batch("remove obsolete source claims");
  }
  purged_index_keys += removed_obsolete_chunks + removed_obsolete_claims;

  const bool changed = purged_blocks > 0 || purged_relations > 0 || purged_sources > 0;
  const auto sequence = apply && changed
      ? AppendEvent(
            "cleanup.completed",
            {},
            {},
            nlohmann::json{
                {"apply", true},
                {"purged_blocks", purged_blocks},
                {"purged_relations", purged_relations},
                {"purged_sources", purged_sources},
                {"purged_index_keys", purged_index_keys},
            })
      : LatestEventSequence();
  const auto next_cursor = [](const auto& rows) {
    return rows.empty() ? std::string{} : rows.back().first;
  };
  return nlohmann::json{
                        {"status", apply ? "completed" : "planned"},
                        {"limit", limit},
                        {"purged_blocks", purged_blocks},
                        {"purged_relations", purged_relations},
                        {"purged_sources", purged_sources},
                        {"purged_index_keys", purged_index_keys},
                        {"migrated_source_records", migrated_source_records},
                        {"removed_obsolete_chunks", removed_obsolete_chunks},
                        {"removed_obsolete_claims", removed_obsolete_claims},
                        {"block_next_cursor", next_cursor(block_tombstones)},
                        {"source_next_cursor", next_cursor(source_tombstones)},
                        {"relation_next_cursor", next_cursor(relation_tombstones)},
                        {"source_record_next_cursor", next_cursor(source_records)},
                        {"obsolete_chunk_next_cursor", next_cursor(obsolete_chunks)},
                        {"obsolete_claim_next_cursor", next_cursor(obsolete_claims)},
                        {"blocks_complete", block_tombstones.size() < limit},
                        {"sources_complete", source_tombstones.size() < limit},
                        {"relations_complete", relation_tombstones.size() < limit},
                        {"source_records_complete", source_records.size() < limit},
                        {"obsolete_chunks_complete", obsolete_chunks.size() < limit},
                        {"obsolete_claims_complete", obsolete_claims.size() < limit},
                        {"event_sequence", sequence},
                        };
}

bool KnowledgeStore::GraphBlockVisible(const nlohmann::json &block,
                                       const nlohmann::json &access) const {
  if (!block.is_object() || IsDeletedRecord(block))
    return false;
  auto scopes =
      JsonStringArray(access.value("scope_ids", nlohmann::json::array()));
  const auto scope = access.value("scope_id", std::string{});
  if (!scope.empty())
    scopes.push_back(scope);
  if (!ScopeAllowed(block.value("scope_ids", nlohmann::json::array()), scopes,
                    RequestOwnerScope(access)))
    return false;
  const auto data = block.value("payload", nlohmann::json::object());
  if (data.is_object() && data.value("visibility", "") == "private" &&
      scopes.empty())
    return false;
  const auto plane = access.value("plane_id", std::string{});
  const auto selected = JsonStringArray(
      access.value("selected_knowledge_ids", nlohmann::json::array()));
  return plane.empty() || block.value("owner_plane_id", "") == plane ||
         std::find(selected.begin(), selected.end(),
                   block.value("knowledge_id", "")) != selected.end();
}

nlohmann::json KnowledgeStore::Neighbors(const std::string &block_id,
                                         const nlohmann::json &access) const {
  const auto view = repository_->CreateReadView();
  const auto block = view->GetJson("blocks:" + block_id);
  if (!block || !GraphBlockVisible(*block, access))
    return {{"neighbors", nlohmann::json::array()}};
  std::map<std::string, nlohmann::json> edges;
  std::size_t remaining_reads = 50000;
  bool complete = true;
  const auto accept = [&](nlohmann::json edge) {
    const auto from =
        view->GetJson("blocks:" + edge.value("from_block_id", ""));
    const auto to = view->GetJson("blocks:" + edge.value("to_block_id", ""));
    auto scopes =
        JsonStringArray(access.value("scope_ids", nlohmann::json::array()));
    const auto scope = access.value("scope_id", std::string{});
    if (!scope.empty())
      scopes.push_back(scope);
    if (!IsDeletedRecord(edge) &&
        ScopeAllowed(edge.value("scope_ids", nlohmann::json::array()),
                     scopes, RequestOwnerScope(access)) &&
        from && to && GraphBlockVisible(*from, access) &&
        GraphBlockVisible(*to, access)) {
      const auto id = edge.value("relation_id", std::string{});
      edge["origin"] = edge.value("origin", "canonical");
      edges[id] = std::move(edge);
    }
  };
  for (const auto *name : {"edges_out:", "edges_in:"}) {
    const auto prefix = std::string(name) + block_id + ":";
    std::string cursor;
    while (true) {
      const auto count = std::min<std::size_t>(128, remaining_reads / 3);
      if (count == 0) {
        complete = false;
        break;
      }
      const auto rows = view->ScanJsonPage(prefix, cursor, count);
      remaining_reads -= rows.size() * 3;
      for (const auto &[key, edge] : rows) {
        (void)key;
        accept(edge);
      }
      if (rows.size() < count)
        break;
      cursor = rows.back().first;
    }
  }
  KnowledgeIndexLinks::View derived(*index_links_, *view);
  for (auto edge : derived.Neighbors(*block, remaining_reads, complete))
    accept(std::move(edge));
  nlohmann::json result = nlohmann::json::array();
  for (auto &[id, edge] : edges) {
    (void)id;
    result.push_back(std::move(edge));
  }
  return {{"neighbors", result},
          {"index_links", derived.Status()},
          {"complete", complete}};
}

nlohmann::json KnowledgeStore::Search(const nlohmann::json& payload) const {
  const std::string query = payload.value("query", std::string{});
  if (query.size() > 64U * 1024U) {
    throw std::runtime_error("knowledge search query exceeds the 64 KiB limit");
  }
  const std::string plane_id = payload.value("plane_id", std::string{});
  const bool list_all = payload.value("list_all", false);
  const auto selected_knowledge_ids =
    payload.contains("selected_knowledge_ids")
      ? JsonStringArray(payload.at("selected_knowledge_ids"))
      : std::vector<std::string>{};
  const std::set<std::string> selected_filter(
    selected_knowledge_ids.begin(),
    selected_knowledge_ids.end());
  if (query.empty() && !list_all && selected_filter.empty()) {
    return nlohmann::json{{"results", nlohmann::json::array()}};
  }
  std::vector<std::string> requested_scopes;
  if (payload.contains("scope_ids") && payload.at("scope_ids").is_array()) {
    requested_scopes = JsonStringArray(payload.at("scope_ids"));
  } else if (const std::string scope_id = payload.value("scope_id", std::string{});
             !scope_id.empty()) {
    requested_scopes.push_back(scope_id);
  }
  const auto owner_scope = RequestOwnerScope(payload);
  const int limit = std::max(1, std::min(100, payload.value("limit", 20)));
  const std::string lowered_query = KnowledgeTextProcessor::Lowercase(query);
  auto query_terms = QueryTerms(query);
  constexpr std::size_t kMaximumIndexedTerms = 32;
  constexpr std::size_t kMaximumIndexedCandidates = 512;
  constexpr std::size_t kMaximumKeysPerPrefix = 1024;
  std::stable_sort(
    query_terms.begin(),
    query_terms.end(),
    [](const std::string& left, const std::string& right) {
      return left.size() > right.size();
    });
  if (query_terms.size() > kMaximumIndexedTerms) {
    query_terms.resize(kMaximumIndexedTerms);
  }
  std::set<std::string> candidate_block_ids;
  // The owner data has its own small budget, so that it does not take the
  // candidates of the plane knowledge.
  constexpr std::size_t kMaximumOwnerCandidatesPerTerm = 32;
  std::set<std::string> owner_candidate_ids;
  if (!list_all) {
    for (const auto& knowledge_id : selected_filter) {
      if (candidate_block_ids.size() >= kMaximumIndexedCandidates) {
        break;
      }
      const auto head = repository_->GetJson("heads:" + knowledge_id);
      if (!head.has_value()) {
        continue;
      }
      const std::string block_id = head->value("head_block_id", std::string{});
      if (!block_id.empty()) {
        candidate_block_ids.insert(block_id);
      }
    }
    // Rank lightweight keys by distinct term coverage before loading blocks.
    std::map<std::string, std::size_t> matches;
    std::size_t key_budget = kMaximumKeysPerPrefix * kMaximumIndexedTerms;
    for (const auto& term : query_terms) {
      std::set<std::string> term_ids;
      if (!plane_id.empty()) {
        if (!owner_scope.empty()) {
          const auto prefix = ScopedRetrievalTermPrefix(plane_id, owner_scope, term);
          for (const auto& key :
               repository_->ScanRetrievalKeys(prefix, kMaximumOwnerCandidatesPerTerm)) {
            if (key.size() > prefix.size()) owner_candidate_ids.insert(key.substr(prefix.size()));
          }
        }
        std::set<std::string> prefixes;
        if (requested_scopes.empty()) {
          prefixes.insert(RetrievalTermPrefix(plane_id, term));
        } else {
          prefixes.insert(ScopedRetrievalTermPrefix(plane_id, "", term));
          for (const auto& scope : requested_scopes)
            prefixes.insert(ScopedRetrievalTermPrefix(plane_id, scope, term));
        }
        for (const auto& prefix : prefixes) {
          if (key_budget == 0) break;
          const auto keys = repository_->ScanRetrievalKeys(
              prefix, std::min(kMaximumKeysPerPrefix, key_budget));
          key_budget -= keys.size();
          for (const auto& key : keys) {
            if (key.size() > prefix.size()) term_ids.insert(key.substr(prefix.size()));
          }
        }
      } else if (selected_filter.empty()) {
        const std::string prefix = "terms:" + term + ":";
        for (const auto& key : repository_->ScanKeys(prefix, kMaximumKeysPerPrefix)) {
          if (key.size() > prefix.size()) term_ids.insert(key.substr(prefix.size()));
        }
      }
      for (const auto& id : term_ids) ++matches[id];
    }
    std::vector<std::pair<std::string, std::size_t>> ranked(matches.begin(), matches.end());
    const auto count = std::min(ranked.size(), kMaximumIndexedCandidates - candidate_block_ids.size());
    std::partial_sort(ranked.begin(), ranked.begin() + count, ranked.end(),
                      [](const auto& a, const auto& b) {
                        return a.second != b.second ? a.second > b.second : a.first < b.first;
                      });
    for (std::size_t i = 0; i < count; ++i) candidate_block_ids.insert(ranked[i].first);
  }

  candidate_block_ids.insert(owner_candidate_ids.begin(), owner_candidate_ids.end());
  std::vector<std::pair<int, nlohmann::json>> scored_results;
  const auto score_block = [&](const nlohmann::json& block) {
    if (IsDeletedRecord(block)) {
      return;
    }
    const auto block_payload = block.value("payload", nlohmann::json::object());
    if (block_payload.is_object() && block_payload.contains("expires_at_epoch_ms") &&
        block_payload.at("expires_at_epoch_ms").is_number_integer() &&
        block_payload.at("expires_at_epoch_ms").get<std::int64_t>() > 0 &&
        block_payload.at("expires_at_epoch_ms").get<std::int64_t>() <=
            static_cast<std::int64_t>(std::time(nullptr)) * 1000) {
      return;
    }
    const std::string knowledge_id = block.value("knowledge_id", std::string{});
    const bool explicitly_selected = selected_filter.contains(knowledge_id);
    const bool owned_by_plane =
      !plane_id.empty() && block.value("owner_plane_id", std::string{}) == plane_id;
    if ((!plane_id.empty() && !explicitly_selected && !owned_by_plane) ||
        (plane_id.empty() && !selected_filter.empty() && !explicitly_selected)) {
      return;
    }
    // Apply the caller's scope before ranking or consuming the result limit.
    if (!plane_id.empty() &&
        !ScopeAllowed(block.value("scope_ids", nlohmann::json::array()), requested_scopes,
                      owner_scope)) {
      return;
    }
    if (!list_all && !IsCurrentSourceRevision(block)) {
      return;
    }
    int score = query.empty() || list_all
                  ? 1
                  : TokenSearchScore(lowered_query, query_terms, BlockSearchText(block), 10);
    if (score <= 0) {
      return;
    }
    const auto neighbors =
        payload.value("include_relations", true)
            ? Neighbors(block.value("block_id", std::string{}), payload)
                  .value("neighbors", nlohmann::json::array())
            : nlohmann::json::array();
    for (const auto& relation : neighbors) {
      score += TokenSearchScore(lowered_query, query_terms, RelationSearchText(relation), 5);
      const std::string from = relation.value("from_block_id", std::string{});
      const std::string to = relation.value("to_block_id", std::string{});
      const std::string neighbor_id =
        from == block.value("block_id", std::string{}) ? to : from;
      const auto neighbor = repository_->GetJson("blocks:" + neighbor_id);
      if (neighbor.has_value() && !IsDeletedRecord(*neighbor) &&
          (list_all || IsCurrentSourceRevision(*neighbor)) &&
          ScopeAllowed(neighbor->value("scope_ids", nlohmann::json::array()), requested_scopes,
                       owner_scope) &&
          (plane_id.empty() || neighbor->value("owner_plane_id", std::string{}) == plane_id)) {
        score += TokenSearchScore(lowered_query, query_terms, BlockSearchText(*neighbor), 3);
      }
    }
    const auto scope_ids = block.value("scope_ids", nlohmann::json::array());
    if (!ScopeAllowed(scope_ids, requested_scopes, owner_scope)) {
      // Private data of another owner is not shown, also not as an id.
      if (!naim::knowledge::ProtectedScopesAdmitted(scope_ids, {})) return;
      scored_results.push_back({score, nlohmann::json{
                                                      {"block_id", block.value("block_id", std::string{})},
                                                      {"knowledge_id", knowledge_id},
                                                      {"score", score},
                                                      {"mode", "redacted"},
                                                      {"redaction", nlohmann::json{{"reason", "out_of_scope"}}},
                                                      }});
    } else {
      const std::string body = block.value("body", std::string{});
      if (!GraphBlockVisible(block, payload))
        return;
      scored_results.push_back(
          {score,
           nlohmann::json{
               {"block_id", block.value("block_id", std::string{})},
               {"knowledge_id", knowledge_id},
               {"version_id", block.value("version_id", std::string{})},
               {"title", block.value("title", std::string{})},
               {"type", block.value("type", std::string("note"))},
               {"scope_ids", scope_ids},
               {"summary", naim::knowledge::ContextUtf8Prefix(body, 240)},
               {"score", score},
               {"confidence", block.value("confidence", 1.0)},
               {"freshness", "current"},
               {"relation_count", neighbors.size()},
               {"shard_id", std::string(KnowledgeStoreKeys::kDefaultShardId)},
               {"content_hash", block.value("content_hash", std::string{})},
               {"redaction", nullptr},
           }});
    }
  };
  std::vector<std::pair<std::string, nlohmann::json>> list_rows;
  if (list_all) {
    list_rows = repository_->ScanJsonPage(
        "blocks:", payload.value("start_after", std::string{}), limit);
    for (const auto& [key, block] : list_rows) {
      (void)key;
      score_block(block);
    }
  } else {
    for (const auto& block_id : candidate_block_ids) {
      const auto block = repository_->GetJson("blocks:" + block_id);
      if (block.has_value()) {
        score_block(*block);
      }
    }
  }
  std::sort(
    scored_results.begin(),
    scored_results.end(),
    [](const auto& left, const auto& right) {
      if (left.first != right.first) {
        return left.first > right.first;
      }
      return left.second.value("block_id", std::string{}) <
             right.second.value("block_id", std::string{});
    });
  nlohmann::json results = nlohmann::json::array();
  for (const auto& [score, result] : scored_results) {
    (void)score;
    results.push_back(result);
    if (!result.contains("redaction") || result.at("redaction").is_null())
      RecordGraphActivity(payload, "node.matched", result.value("block_id", ""));
    if (static_cast<int>(results.size()) >= limit) {
      break;
    }
  }
  return nlohmann::json{
    {"results", results},
    {"next_cursor", list_rows.empty() ? std::string{} : list_rows.back().first},
    {"complete", !list_all || list_rows.size() < static_cast<std::size_t>(limit)},
  };
}

nlohmann::json KnowledgeStore::Context(const nlohmann::json& payload) const {
  const std::lock_guard lock(mutation_mutex_);
  RecordGraphActivity(payload, "retrieval.started");
  auto request = naim::knowledge::KnowledgeJsonCodec::ContextRequestFromJson(payload);
  if (request.token_budget < 1)
    throw std::invalid_argument("context token budget must be positive");
  const auto search = Search(nlohmann::json{
                                            {"_retrieval_trace", payload.value("_retrieval_trace", nlohmann::json::object())},
                                            {"query", request.query},
                                            {"scope_ids", payload.value("scope_ids", request.scope_id.empty() ? nlohmann::json::array() : nlohmann::json::array({request.scope_id}))},
                                            {"plane_id", request.plane_id},
                                            {"scope_id", request.scope_id},
                                            {"selected_knowledge_ids", payload.value("selected_knowledge_ids", nlohmann::json::array())},
                                            {"owner_scope", RequestOwnerScope(payload)},
                                            {"limit", std::max(1, std::min(20, request.token_budget / 600))},
                                            });
  nlohmann::json context = nlohmann::json::array();
  nlohmann::json redacted = nlohmann::json::array();
  for (const auto& result : search.value("results", nlohmann::json::array())) {
    if (!result.value("mode", std::string{}).empty() || !result.at("redaction").is_null()) {
      redacted.push_back(result);
      continue;
    }
    const auto stored =
        repository_->GetJson("blocks:" + result.value("block_id", ""));
    if (!stored || !GraphBlockVisible(*stored, payload))
      continue;
    const auto data = stored->value("payload", nlohmann::json::object());
    if (!stored->value("interaction_retrievable",
                       data.is_object()
                           ? data.value("interaction_retrievable", true)
                           : true))
      continue;
    RecordGraphActivity(payload, "node.read", result.value("block_id", ""));
    nlohmann::json entry{
                         {"block_id", result.value("block_id", std::string{})},
                         {"knowledge_id", result.value("knowledge_id", std::string{})},
                         {"version_id", result.value("version_id", std::string{})},
                         {"shard_id", result.value("shard_id", std::string(KnowledgeStoreKeys::kDefaultShardId))},
                         {"title", result.value("title", std::string{})},
                         {"text", result.value("summary", std::string{})},
                         {"relations", nlohmann::json::array()},
                         {"provenance", nlohmann::json::array()},
                         {"confidence", result.value("confidence", 1.0)},
                         {"freshness", result.value("freshness", std::string("current"))},
                         {"content_hash", result.value("content_hash", std::string{})},
                         };
    context.push_back(entry);
  }
  nlohmann::json graph_warnings = nlohmann::json::array();
  std::set<std::string> context_ids;
  for (const auto &item : context)
    context_ids.insert(item.at("block_id"));
  if (request.include_graph && request.max_graph_depth > 0 && !context.empty()) {
    nlohmann::json centers = nlohmann::json::array();
    for (const auto& entry : context) centers.push_back(entry.at("block_id"));
    const auto graph = GraphNeighborhood({
        {"center_ids", centers}, {"depth", request.max_graph_depth},
        {"plane_id", request.plane_id},
        {"scope_ids", payload.value("scope_ids", request.scope_id.empty()
            ? nlohmann::json::array() : nlohmann::json::array({request.scope_id}))},
        {"selected_knowledge_ids", payload.value("selected_knowledge_ids", nlohmann::json::array())},
        {"owner_scope", RequestOwnerScope(payload)},
        {"_retrieval_trace", payload.value("_retrieval_trace", nlohmann::json::object())},
        {"max_nodes", 1000}, {"max_edges", 4000}});
    graph_warnings = graph.value("warnings", nlohmann::json::array());
    std::vector<std::pair<int, nlohmann::json>> expanded;
    for (const auto &node : graph.at("nodes")) {
      const auto id = node.at("block_id").get<std::string>();
      if (context_ids.contains(id))
        continue;
      const auto block = repository_->GetJson("blocks:" + id);
      if (!block || !GraphBlockVisible(*block, payload) || !IsCurrentSourceRevision(*block))
        continue;
      const auto data = block->value("payload", nlohmann::json::object());
      if (!block->value("interaction_retrievable",
                        data.is_object()
                            ? data.value("interaction_retrievable", true)
                            : true))
        continue;
      const auto score = TokenSearchScore(
          KnowledgeTextProcessor::Lowercase(request.query),
          QueryTerms(request.query), BlockSearchText(*block), 10);
      expanded.emplace_back(
          score,
          nlohmann::json{
              {"block_id", id},
              {"knowledge_id", block->value("knowledge_id", "")},
              {"version_id", block->value("version_id", "")},
              {"shard_id", std::string(KnowledgeStoreKeys::kDefaultShardId)},
              {"title", block->value("title", "")},
              {"text", naim::knowledge::ContextUtf8Prefix(
                           block->value("body", ""), 240)},
              {"relations", nlohmann::json::array()},
              {"provenance",
               nlohmann::json::array({{{"source", "graph_expansion"}}})},
              {"confidence", block->value("confidence", 1.0)},
              {"freshness", "current"},
              {"content_hash", block->value("content_hash", "")}});
    }
    std::sort(expanded.begin(), expanded.end(),
              [](const auto &left, const auto &right) {
                if (left.first != right.first)
                  return left.first > right.first;
                return left.second.at("block_id") < right.second.at("block_id");
              });
    for (auto &[score, entry] : expanded) {
      (void)score;
      context.push_back(std::move(entry));
    }
    for (auto& entry : context) for (const auto& edge : graph.at("edges")) {
      if (edge.at("from_block_id") == entry.at("block_id") ||
          edge.at("to_block_id") == entry.at("block_id")) entry["relations"].push_back(edge);
    }
  }
  if (!request.plane_id.empty() && payload.contains("capsule_id")) {
    const std::string prefix =
      "overlays:" + request.plane_id + ":" + payload.value("capsule_id", std::string{}) + ":";
    auto overlays = repository_->ScanJson(prefix);
    std::reverse(overlays.begin(), overlays.end());
    for (const auto& [key, overlay] : overlays) {
      for (const auto& block : overlay.value("proposed_blocks", nlohmann::json::array())) {
        if (!block.is_object()) {
          continue;
        }
        context.push_back(nlohmann::json{
                                         {"block_id", block.value("block_id", std::string{})},
                                         {"knowledge_id", block.value("knowledge_id", std::string{})},
                                         {"version_id", block.value("version_id", std::string("overlay"))},
                                         {"shard_id", "overlay"},
                                         {"title", block.value("title", std::string{})},
                                         {"text", block.value("body", std::string{})},
                                         {"relations", nlohmann::json::array()},
                                         {"provenance", nlohmann::json::array({nlohmann::json{{"source", "overlay"}}})},
                                         {"confidence", overlay.value("confidence", 1.0)},
                                         {"freshness", "overlay"},
                                         {"content_hash", block.value("content_hash", std::string{})},
                                         });
      }
    }
  }
  nlohmann::json packed = nlohmann::json::array();
  bool budget_limited = false;
  std::set<std::string> packed_ids;
  for (auto entry : context) {
    const auto entry_id = entry.value("block_id", std::string{});
    if (!packed_ids.insert(entry_id).second)
      continue;
    const auto original_text = entry.value("text", std::string{});
    auto candidate = packed;
    candidate.push_back(entry);
    if (naim::knowledge::EstimateContextTokens(candidate) >
        request.token_budget) {
      budget_limited = true;
      entry["text"] = "";
      auto minimum = packed;
      minimum.push_back(entry);
      while (naim::knowledge::EstimateContextTokens(minimum) >
                 request.token_budget &&
             !entry["relations"].empty()) {
        entry["relations"].erase(entry["relations"].end() - 1);
        minimum.back() = entry;
      }
      if (naim::knowledge::EstimateContextTokens(minimum) >
          request.token_budget)
        continue;
      const auto &original = original_text;
      std::size_t low = 0, high = original.size();
      while (low < high) {
        const auto middle = low + (high - low + 1) / 2;
        entry["text"] = naim::knowledge::ContextUtf8Prefix(original, middle);
        candidate = packed;
        candidate.push_back(entry);
        if (naim::knowledge::EstimateContextTokens(candidate) <=
            request.token_budget)
          low = middle;
        else
          high = middle - 1;
      }
      entry["text"] = naim::knowledge::ContextUtf8Prefix(original, low);
    }
    packed.push_back(std::move(entry));
  }
  if (budget_limited)
    graph_warnings.push_back(
        "Knowledge context was limited by its token budget.");
  return nlohmann::json{
      {"request_id", request.request_id},
      {"context", packed},
      {"redacted", redacted},
      {"warnings", graph_warnings},
  };
}

nlohmann::json KnowledgeStore::BuildCapsule(const nlohmann::json& payload) {
  naim::knowledge::CapsuleManifest manifest;
  manifest.capsule_id = payload.value("capsule_id", NewId("cap"));
  manifest.plane_id = payload.value("plane_id", std::string{});
  if (manifest.plane_id.empty()) {
    throw std::runtime_error("plane_id is required");
  }
  manifest.storage_engine = "rocksdb";
  manifest.storage_profile = payload.value("storage_profile", std::string("capsule-base"));
  manifest.base_event_seq = LatestEventSequence();
  manifest.created_at = UtcNow();
  manifest.policy = payload.value("policy", nlohmann::json::object());
  manifest.indexes = nlohmann::json{{"text", "idx_" + std::to_string(manifest.base_event_seq)}};
  manifest.included = payload.value("included", nlohmann::json::array());
  const auto manifest_json = naim::knowledge::KnowledgeJsonCodec::ToJson(manifest);
  rocksdb::WriteBatch batch;
  batch.Put("capsules:" + manifest.capsule_id, manifest_json.dump());
  for (const auto& item : manifest.included) {
    const std::string block_id =
      item.is_string() ? item.get<std::string>() : item.value("block_id", std::string{});
    if (!block_id.empty()) {
      batch.Put("capsule_members:" + manifest.capsule_id + ":" + block_id, manifest_json.dump());
    }
  }
  repository_->Write(batch, "write capsule");
  AppendEvent("capsule.published", {}, {}, manifest_json);
  return nlohmann::json{{"capsule_id", manifest.capsule_id}, {"manifest", manifest_json}};
}

nlohmann::json KnowledgeStore::ReadCapsule(const std::string& capsule_id) const {
  const auto manifest = repository_->GetJson("capsules:" + capsule_id);
  if (!manifest.has_value()) {
    return nlohmann::json{{"error", "not_found"}, {"message", "capsule not found"}};
  }
  if (!manifest->is_object() || manifest->value("capsule_id", std::string{}) != capsule_id) {
    return nlohmann::json{{"error", "invalid_capsule"}, {"message", "capsule manifest is invalid"}};
  }
  return nlohmann::json{{"manifest", *manifest}, {"status", "valid"}};
}

nlohmann::json KnowledgeStore::IngestSource(const nlohmann::json& payload) {
  auto request = naim::knowledge::KnowledgeJsonCodec::SourceIngestRequestFromJson(payload);
  static const std::set<std::string> kAllowedKinds{
    "document",
    "api",
    "operator",
    "agent",
    "runtime",
    "web",
  };
  if (kAllowedKinds.find(request.source_kind) == kAllowedKinds.end()) {
    const auto sequence = AppendEvent(
      "source.rejected",
      {},
      {},
      nlohmann::json{{"source_kind", request.source_kind}, {"reason", "unsupported_source_kind"}});
    return nlohmann::json{
                          {"status", "rejected"},
                          {"reason", "unsupported_source_kind"},
                          {"source_event_sequence", sequence},
                          };
  }
  if (request.content.empty() && request.content_hash.empty()) {
    const auto sequence = AppendEvent(
      "source.rejected",
      {},
      {},
      nlohmann::json{{"source_kind", request.source_kind}, {"reason", "missing_content"}});
    return nlohmann::json{
                          {"status", "rejected"},
                          {"reason", "missing_content"},
                          {"source_event_sequence", sequence},
                          };
  }
  if (request.content_hash.empty()) {
    request.content_hash = naim::ComputeSha256Hex(request.content);
  }
  const std::set<std::string> requested_scopes(request.scope_ids.begin(), request.scope_ids.end());
  const std::string source_identity = requested_scopes.empty()
      ? request.source_kind + "\n" + request.source_ref + "\n" + request.content_hash
      : nlohmann::json::array(
          {request.source_kind, request.source_ref, request.content_hash, requested_scopes}).dump();
  const std::string source_key = naim::ComputeSha256Hex(source_identity);

  std::lock_guard lock(mutation_mutex_);
  const std::string revision_key = request.source_ref.empty()
      ? std::string{}
      : SourceRevisionIndexKey(request.source_kind, request.source_ref, requested_scopes, "");
  const bool has_revision = !revision_key.empty() && repository_->GetRaw(revision_key).has_value();
  const auto find_duplicate = [&](const std::optional<nlohmann::json>& source)
      -> std::optional<nlohmann::json> {
    if (!source || IsDeletedRecord(*source) ||
        (!revision_key.empty() && source->value("source_kind", "") != request.source_kind) ||
        (has_revision && source->value("source_ref", "") != request.source_ref)) {
      return std::nullopt;
    }
    const auto block_id = source->value("block_id", std::string{});
    const auto block = repository_->GetJson("blocks:" + block_id);
    if (!block || IsDeletedRecord(*block)) {
      return std::nullopt;
    }
    const auto scopes = JsonStringArray(block->value("scope_ids", nlohmann::json::array()));
    if (requested_scopes != std::set<std::string>(scopes.begin(), scopes.end())) {
      return std::nullopt;
    }
    const auto sequence = AppendEvent(
      "source.duplicate",
      {},
      {block_id},
      nlohmann::json{{"source_key", source_key}, {"content_hash", request.content_hash}});
    return nlohmann::json{
      {"status", "duplicate"},
      {"source_block_id", block_id},
      {"source_event_id", source->value("event_id", std::string{})},
      {"event_sequence", sequence},
    };
  };

  const auto existing = repository_->GetJson("sources:" + source_key);
  if (const auto duplicate = find_duplicate(existing)) {
    return *duplicate;
  }
  const std::string hash_prefix = "source_hash:" + request.content_hash + ":";
  constexpr std::size_t kPageSize = 128;
  std::string cursor;
  while (true) {
    const auto hash_hits = repository_->ScanRawPage(hash_prefix, cursor, kPageSize);
    for (const auto& hit : hash_hits) {
      auto existing_source_key = hit.second;
      const auto legacy_value = nlohmann::json::parse(existing_source_key, nullptr, false);
      if (legacy_value.is_object()) {
        existing_source_key = legacy_value.value("source_key", std::string{});
      }
      if (existing_source_key == source_key) {
        continue;
      }
      const auto source = repository_->GetJson("sources:" + existing_source_key);
      if (const auto duplicate = find_duplicate(source)) {
        return *duplicate;
      }
    }
    if (hash_hits.size() < kPageSize) {
      break;
    }
    cursor = hash_hits.back().first;
  }

  naim::knowledge::KnowledgeBlock block;
  block.block_id = NewId("src");
  block.knowledge_id = "source." + source_key.substr(0, 16);
  block.version_id = "v1";
  block.type = "source";
  block.title =
    request.metadata.value("title", request.source_ref.empty() ? request.source_kind : request.source_ref);
  block.body = request.content;
  block.content_hash = request.content_hash;
  block.created_at = UtcNow();
  block.created_by = "source-ingest";
  block.source_ids = {source_key};
  block.scope_ids = request.scope_ids;
  const auto chunks = KnowledgeTextProcessor::ChunkSource(source_key, block.block_id, request.content);
  const auto claims = KnowledgeTextProcessor::ExtractClaims(source_key, block.block_id, chunks);
  nlohmann::json relation_candidates = nlohmann::json::array();
  for (const auto& claim : claims) {
    relation_candidates.push_back(nlohmann::json{
                                                 {"from_block_id", block.block_id},
                                                 {"to_block_id", ""},
                                                 {"type", "supports"},
                                                 {"claim_id", claim.value("claim_id", std::string{})},
                                                 {"confidence", claim.value("confidence", 0.5)},
                                                 });
  }
  block.payload = nlohmann::json{
                                 {"source_kind", request.source_kind},
                                 {"source_ref", request.source_ref},
                                 {"metadata", request.metadata},
                                 {"provenance", nlohmann::json{{"content_hash", request.content_hash}}},
                                 {"chunk_count", chunks.size()},
                                 {"claim_count", claims.size()},
                                 };

  const auto written = WriteBlockRecord(naim::knowledge::KnowledgeJsonCodec::ToJson(block));
  const std::string event_id = NewId("evt_source");
  const auto sequence = AppendEvent(
    "source.ingested",
    {block.knowledge_id},
    {block.block_id},
    nlohmann::json{
                   {"source_kind", request.source_kind},
                   {"source_ref", request.source_ref},
                   {"content_hash", request.content_hash},
                   {"block_id", block.block_id},
                   });
  nlohmann::json source_record{
                               {"source_key", source_key},
                               {"source_kind", request.source_kind},
                               {"source_ref", request.source_ref},
                               {"content_hash", request.content_hash},
                               {"block_id", block.block_id},
                               {"event_id", event_id},
                               {"status", "accepted"},
                               {"metadata", request.metadata},
                               {"created_at", block.created_at},
                               };
  rocksdb::WriteBatch batch;
  if (existing) {
    const auto previous_block_id = existing->value("block_id", std::string{});
    if (!previous_block_id.empty()) {
      batch.Delete("source_by_block:" + previous_block_id);
    }
  }
  batch.Delete("tombstones:sources:" + source_key);
  batch.Put("sources:" + source_key, source_record.dump());
  batch.Put("source_hash:" + request.content_hash + ":" + source_key, source_key);
  batch.Put("source_by_block:" + block.block_id, source_key);
  if (!revision_key.empty()) {
    batch.Put(
      "source_by_ref:" + naim::ComputeSha256Hex(request.source_ref) + ":" + source_key,
      source_key);
    batch.Put(revision_key, block.block_id);
  }
  repository_->Write(batch, "write source ingest records");
  return nlohmann::json{
                        {"status", "accepted"},
                        {"source_event_id", event_id},
                        {"source_block_id", block.block_id},
                        {"event_sequence", sequence},
                        {"block", written.value("block", nlohmann::json::object())},
                        {"chunks", chunks},
                        {"claims", claims},
                        {"relation_candidates", relation_candidates},
                        {"provenance", nlohmann::json{{"source_key", source_key}, {"content_hash", request.content_hash}}},
                        {"index_triggers", nlohmann::json::array({"text", "catalog", "capsule-delta"})},
                        };
}

nlohmann::json KnowledgeStore::WriteOverlay(const nlohmann::json& payload) {
  std::lock_guard lock(mutation_mutex_);
  auto proposal = naim::knowledge::KnowledgeJsonCodec::OverlayFromJson(payload);
  if (proposal.overlay_change_id.empty()) {
    proposal.overlay_change_id = NewId("ov");
  }
  if (proposal.plane_id.empty() || proposal.capsule_id.empty()) {
    throw std::runtime_error("plane_id and capsule_id are required");
  }
  if (proposal.created_at.empty()) {
    proposal.created_at = UtcNow();
  }
  if (proposal.created_by.empty()) {
    proposal.created_by = "plane-runtime";
  }
  const auto sequence = AppendEvent(
    "overlay.proposed",
    {},
    {},
    nlohmann::json{{"overlay_change_id", proposal.overlay_change_id}});
  auto proposal_json = naim::knowledge::KnowledgeJsonCodec::ToJson(proposal);
  proposal_json["overlay_event_seq"] = sequence;
  if (ProtectedPlaneRequested(payload)) {
    proposal_json["protected_plane"] = true;
  }
  // The limit stays with the proposal, whoever starts the merge.
  proposal_json.update(PlaneLimit(payload));
  const std::string sequence_key = KnowledgeStoreKeys::EventKey(sequence).substr(std::string("events:").size());
  rocksdb::WriteBatch batch;
  batch.Put(
    "overlays:" + proposal.plane_id + ":" + proposal.capsule_id + ":" + sequence_key + ":" +
      proposal.overlay_change_id,
    proposal_json.dump());
  batch.Put("overlay_by_id:" + proposal.overlay_change_id, proposal_json.dump());
  repository_->Write(batch, "write overlay");
  return nlohmann::json{
                        {"overlay_change_id", proposal.overlay_change_id},
                        {"status", "stored"},
                        {"event_sequence", sequence},
                        {"overlay_event_seq", sequence},
                        };
}

nlohmann::json KnowledgeStore::ScheduleReplicaMerge(const nlohmann::json& payload) {
  const std::string plane_id = payload.value("plane_id", std::string{});
  const std::string capsule_id = payload.value("capsule_id", std::string{});
  if (plane_id.empty() || capsule_id.empty()) {
    throw std::runtime_error("plane_id and capsule_id are required");
  }
  const std::string cadence = payload.value("cadence", std::string("daily"));
  if (cadence != "daily") {
    throw std::runtime_error("only daily replica merge cadence is supported");
  }
  const std::string next_run_at = payload.value("next_run_at", UtcNow());
  nlohmann::json schedule{
                          {"plane_id", plane_id},
                          {"capsule_id", capsule_id},
                          {"cadence", cadence},
                          {"protected_plane", ProtectedPlaneRequested(payload)},
                          {"next_run_at", next_run_at},
                          {"last_checkpoint", nlohmann::json::object()},
                          {"status", "scheduled"},
                          {"updated_at", UtcNow()},
                          };
  repository_->PutJson("replica_schedules:" + plane_id + ":" + capsule_id, schedule);
  AppendEvent(
    "replica.merge.scheduled",
    {},
    {},
    nlohmann::json{{"plane_id", plane_id}, {"capsule_id", capsule_id}, {"cadence", cadence}});
  return schedule;
}

nlohmann::json KnowledgeStore::RunScheduledReplicaMerges(const nlohmann::json& payload) {
  const bool force = payload.value("force", false);
  const std::string plane_filter = payload.value("plane_id", std::string{});
  nlohmann::json jobs = nlohmann::json::array();
  for (const auto& [key, schedule] : repository_->ScanJson("replica_schedules:")) {
    if (schedule.value("status", std::string{}) != "scheduled") {
      continue;
    }
    const std::string plane_id = schedule.value("plane_id", std::string{});
    if (!plane_filter.empty() && plane_filter != plane_id) {
      continue;
    }
    if (!force) {
      // Controller owns wall-clock cadence; the runtime reconciles schedules selected by controller.
    }
    if (ProtectedPlaneRequested(payload) || schedule.value("protected_plane", false)) {
      jobs.push_back(BuildProtectedReplicaMergeSkip(
        plane_id,
        schedule.value("capsule_id", std::string{})));
      continue;
    }
    auto merge = PlaneLimit(payload);
    merge["plane_id"] = plane_id;
    merge["capsule_id"] = schedule.value("capsule_id", std::string{});
    merge["reason"] = "scheduled";
    auto result = TriggerReplicaMerge(merge);
    jobs.push_back(result);
    auto updated = schedule;
    updated["last_checkpoint"] = result.value("checkpoint", nlohmann::json::object());
    updated["next_run_at"] = UtcNow();
    updated["updated_at"] = UtcNow();
    repository_->PutJson(key, updated);
  }
  return nlohmann::json{{"jobs", jobs}, {"status", "completed"}};
}

nlohmann::json KnowledgeStore::TriggerReplicaMerge(const nlohmann::json& payload) {
  std::lock_guard lock(mutation_mutex_);
  naim::knowledge::ReplicaMergeCheckpoint checkpoint;
  checkpoint.replica_merge_id = NewId("rm");
  checkpoint.plane_id = payload.value("plane_id", std::string{});
  checkpoint.capsule_id = payload.value("capsule_id", std::string{});
  if (checkpoint.plane_id.empty() || checkpoint.capsule_id.empty()) {
    throw std::runtime_error("plane_id and capsule_id are required");
  }
  if (ProtectedPlaneRequested(payload)) {
    return BuildProtectedReplicaMergeSkip(checkpoint.plane_id, checkpoint.capsule_id);
  }
  checkpoint.base_event_seq = payload.value(
    "base_event_seq", naim::knowledge::KnowledgeSequence{0});
  checkpoint.overlay_event_seq_from =
    LastCheckpointSequence(checkpoint.plane_id, checkpoint.capsule_id) + 1;
  checkpoint.canonical_event_seq_before = LatestEventSequence();
  checkpoint.started_at = UtcNow();
  AppendEvent(
    "replica.merge.started",
    {},
    {},
    nlohmann::json{
                   {"replica_merge_id", checkpoint.replica_merge_id},
                   {"plane_id", checkpoint.plane_id},
                   {"capsule_id", checkpoint.capsule_id},
                   });

  int accepted = 0;
  int review = 0;
  int rejected = 0;
  auto last_overlay_seq = checkpoint.overlay_event_seq_from - 1;
  const std::string replica_key = checkpoint.plane_id + ":" + checkpoint.capsule_id;
  const auto validate_records = [&](nlohmann::json& overlay, const char* field,
                                    const char* id_field, const char* id_prefix,
                                    bool blocks, auto overlay_seq) {
    auto& records = overlay.at(field);
    if (!records.is_array()) {
      return false;
    }
    std::set<std::string> ids;
    for (std::size_t index = 0; index < records.size(); ++index) {
      auto& record = records[index];
      if (!record.is_object()) {
        return false;
      }
      const auto id = record.find(id_field);
      if (id != record.end() && !id->is_string()) {
        return false;
      }
      if (id == record.end() || id->get_ref<const std::string&>().empty()) {
        // A retry reuses IDs even if a record write committed before merge progress did.
        record[id_field] = std::string(id_prefix) + "overlay_" + std::to_string(overlay_seq) +
                           "_" + std::to_string(index);
      }
      const auto record_id = record.at(id_field).get<std::string>();
      if (!ids.insert(record_id).second) {
        return false;
      }
      if (blocks) {
        naim::knowledge::KnowledgeBlock block;
        try {
          block = naim::knowledge::KnowledgeJsonCodec::BlockFromJson(record);
        } catch (const nlohmann::json::exception&) {
          return false;
        }
        if (block.text_index_mode != "full" && block.text_index_mode != "none") {
          return false;
        }
        const auto expected = record.find("expected_version_id");
        if (expected != record.end() && !expected->is_string()) {
          return false;
        }
      } else {
        try {
          const auto relation = naim::knowledge::KnowledgeJsonCodec::RelationFromJson(record);
          if (relation.from_block_id.empty() || relation.to_block_id.empty()) {
            return false;
          }
        } catch (const nlohmann::json::exception&) {
          return false;
        }
      }
    }
    return true;
  };
  const auto validate_targets = [&](const ProposalRecords& records) {
    for (const auto& record : records.first) {
      const auto block = naim::knowledge::KnowledgeJsonCodec::BlockFromJson(record);
      const auto stored = repository_->GetJson("blocks:" + block.block_id);
      if (stored && stored->value("knowledge_id", "") !=
                        KnowledgeStoreKeys::KnowledgeId(block.knowledge_id, block.block_id)) {
        return false;
      }
      if (const auto expected = record.find("expected_version_id"); expected != record.end()) {
        const auto current = stored && !IsDeletedRecord(*stored)
            ? stored->value("version_id", std::string{}) : std::string{};
        if (*expected != current) {
          return false;
        }
      }
    }
    return std::ranges::none_of(records.second, [&](const auto& record) {
      return repository_->GetRaw("relations:" + record.at("relation_id").template get<std::string>())
          .has_value();
    });
  };

  try {
    for (const auto& [key, overlay_json] : repository_->ScanJson("overlays:" + replica_key + ":")) {
      const auto overlay_seq = overlay_json.value(
        "overlay_event_seq", naim::knowledge::KnowledgeSequence{0});
      if (overlay_seq < checkpoint.overlay_event_seq_from) {
        continue;
      }
      // Reads within the proposal include the writes of earlier records.
      rocksdb::WriteBatchWithIndex pending(rocksdb::BytewiseComparator(), 0, true);
      int written = 0;
      bool queued_review = false;
      const bool protected_overlay = overlay_json.value("protected_plane", false);
      if (!protected_overlay) {
        const auto proposal = naim::knowledge::KnowledgeJsonCodec::OverlayFromJson(overlay_json);
        std::string conflict_knowledge_id;
        if (proposal.base_versions.is_object()) {
          for (const auto& item : proposal.base_versions.items()) {
            const auto current_head = ResolveHead(item.key()).value("head", nlohmann::json(nullptr));
            const auto expected = item.value().is_string()
                ? item.value().get<std::string>() : std::string{};
            if (!current_head.is_null() && current_head.value("version_id", "") != expected) {
              conflict_knowledge_id = item.key();
              break;
            }
          }
        }
        auto prepared = overlay_json;
        prepared["proposed_blocks"] = proposal.proposed_blocks;
        prepared["proposed_relations"] = proposal.proposed_relations;
        std::string review_type;
        std::optional<ProposalRecords> records;
        if (!conflict_knowledge_id.empty()) {
          review_type = "version_conflict";
        } else if (proposal.confidence < 0.5) {
          review_type = "low_confidence";
        } else if (!validate_records(prepared, "proposed_blocks", "block_id", "blk_", true, overlay_seq) ||
                   !validate_records(prepared, "proposed_relations", "relation_id", "rel_", false, overlay_seq)) {
          review_type = "invalid_overlay";
        } else {
          records = AdmitProposal(ClientSyncPlaneWriteGuard(
              *repository_, PlaneLimit(payload).empty() ? overlay_json : payload), prepared);
          if (!records) {
            review_type = "plane_limit";
          } else if (!validate_targets(*records)) {
            records.reset();
            review_type = "invalid_overlay";
          }
        }
        if (records) {
          written = WriteProposal(*records, pending);
        } else {
          naim::knowledge::ReviewItem item;
          item.review_id = "rev_overlay_" + std::to_string(overlay_seq);
          item.overlay_change_id = proposal.overlay_change_id;
          item.knowledge_id = conflict_knowledge_id.empty() ? proposal.plane_id : conflict_knowledge_id;
          item.type = review_type;
          item.created_at = UtcNow();
          item.safe_summary = "Knowledge overlay requires review";
          item.conflicts = nlohmann::json::array({overlay_json});
          if (!repository_->GetRaw("review_items:" + item.review_id)) {
            PersistReviewItem(item, &pending);
          }
          queued_review = true;
        }
      }
      // Only advance after the overlay has been applied, reviewed, or skipped.
      const auto progress = std::max(last_overlay_seq, overlay_seq);
      pending.Put("replica_progress:" + replica_key, std::to_string(progress));
      repository_->Write(*pending.GetWriteBatch(), "apply knowledge overlay");
      accepted += written;
      review += queued_review ? 1 : 0;
      rejected += protected_overlay ? 1 : 0;
      last_overlay_seq = progress;
    }
    checkpoint.overlay_event_seq_to = last_overlay_seq;
    checkpoint.status = "completed";
    checkpoint.completed_at = UtcNow();
    checkpoint.canonical_event_seq_after = AppendEvent(
      "replica.merge.completed",
      {},
      {},
      nlohmann::json{
                     {"replica_merge_id", checkpoint.replica_merge_id},
                     {"plane_id", checkpoint.plane_id},
                     {"capsule_id", checkpoint.capsule_id},
                     {"accepted", accepted},
                     {"review", review},
                     {"rejected", rejected},
                     {"capsule_publication", accepted > 0 ? "delta_requested" : "skipped"},
                     });
  } catch (const std::exception& error) {
    checkpoint.status = "failed";
    checkpoint.completed_at = UtcNow();
    checkpoint.overlay_event_seq_to = last_overlay_seq;
    checkpoint.canonical_event_seq_after = LatestEventSequence();
    AppendEvent(
      "replica.merge.failed",
      {},
      {},
      nlohmann::json{
                     {"replica_merge_id", checkpoint.replica_merge_id},
                     {"plane_id", checkpoint.plane_id},
                     {"capsule_id", checkpoint.capsule_id},
                     {"message", error.what()},
                     });
  }
  const auto checkpoint_json = naim::knowledge::KnowledgeJsonCodec::ToJson(checkpoint);
  repository_->PutJson(
    "replica_checkpoints:" + checkpoint.plane_id + ":" + checkpoint.capsule_id + ":" +
      checkpoint.replica_merge_id,
    checkpoint_json);
  return nlohmann::json{
                        {"replica_merge_id", checkpoint.replica_merge_id},
                        {"status", checkpoint.status},
                        {"accepted", accepted},
                        {"review", review},
                        {"rejected", rejected},
                        {"checkpoint", checkpoint_json},
                        };
}

nlohmann::json KnowledgeStore::ReconcileDailyReplicaSchedules(const nlohmann::json& payload) {
  nlohmann::json reconciled = nlohmann::json::array();
  nlohmann::json skipped = nlohmann::json::array();
  const std::string plane_filter = payload.value("plane_id", std::string{});
  for (const auto& [key, schedule] : repository_->ScanJson("replica_schedules:")) {
    if (schedule.value("cadence", std::string("daily")) != "daily") {
      skipped.push_back(nlohmann::json{{"key", key}, {"reason", "non_daily"}});
      continue;
    }
    const std::string plane_id = schedule.value("plane_id", std::string{});
    if (!plane_filter.empty() && plane_filter != plane_id) {
      continue;
    }
    if (ProtectedPlaneRequested(payload) || schedule.value("protected_plane", false)) {
      skipped.push_back(nlohmann::json{
                                       {"plane_id", plane_id},
                                       {"capsule_id", schedule.value("capsule_id", std::string{})},
                                       {"reason", "protected_plane"}});
      continue;
    }
    auto merge = PlaneLimit(payload);
    merge["plane_id"] = plane_id;
    merge["capsule_id"] = schedule.value("capsule_id", std::string{});
    merge["reason"] = "daily_reconcile";
    reconciled.push_back(TriggerReplicaMerge(merge));
  }
  return nlohmann::json{{"status", "completed"}, {"reconciled", reconciled}, {"skipped", skipped}};
}

nlohmann::json KnowledgeStore::ReplicaMergeStatus(const std::string& plane_id) const {
  nlohmann::json latest = nullptr;
  std::string latest_started;
  const std::string prefix =
    plane_id.empty() ? std::string("replica_checkpoints:") : "replica_checkpoints:" + plane_id + ":";
  for (const auto& [key, checkpoint] : repository_->ScanJson(prefix)) {
    if (checkpoint.value("status", std::string{}) != "completed") {
      continue;
    }
    const std::string started = checkpoint.value("started_at", std::string{});
    if (latest.is_null() || started > latest_started) {
      latest = checkpoint;
      latest_started = started;
    }
  }
  return nlohmann::json{
                        {"last_successful_checkpoint", latest},
                        {"status", latest.is_null() ? "skipped" : "completed"},
                        };
}

bool KnowledgeStore::ProtectedPlaneRequested(const nlohmann::json& payload) const {
  if (protected_plane_) {
    return true;
  }
  if (!payload.contains("protected_plane")) {
    return false;
  }
  const auto& value = payload.at("protected_plane");
  if (value.is_boolean()) {
    return value.get<bool>();
  }
  if (value.is_string()) {
    const std::string text = KnowledgeTextProcessor::Lowercase(value.get<std::string>());
    return text == "1" || text == "true" || text == "yes";
  }
  return false;
}

nlohmann::json KnowledgeStore::BuildProtectedReplicaMergeSkip(
  const std::string& plane_id,
  const std::string& capsule_id) {
  naim::knowledge::ReplicaMergeCheckpoint checkpoint;
  checkpoint.replica_merge_id = NewId("rm");
  checkpoint.plane_id = plane_id;
  checkpoint.capsule_id = capsule_id;
  checkpoint.base_event_seq = 0;
  checkpoint.overlay_event_seq_from = LastCheckpointSequence(plane_id, capsule_id) + 1;
  checkpoint.overlay_event_seq_to = checkpoint.overlay_event_seq_from - 1;
  checkpoint.canonical_event_seq_before = LatestEventSequence();
  checkpoint.started_at = UtcNow();
  checkpoint.completed_at = checkpoint.started_at;
  checkpoint.status = "skipped";
  checkpoint.canonical_event_seq_after = AppendEvent(
    "replica.merge.skipped",
    {},
    {},
    nlohmann::json{
                   {"replica_merge_id", checkpoint.replica_merge_id},
                   {"plane_id", checkpoint.plane_id},
                   {"capsule_id", checkpoint.capsule_id},
                   {"reason", "protected_plane"},
                   });
  const auto checkpoint_json = naim::knowledge::KnowledgeJsonCodec::ToJson(checkpoint);
  repository_->PutJson(
    "replica_checkpoints:" + checkpoint.plane_id + ":" + checkpoint.capsule_id + ":" +
      checkpoint.replica_merge_id,
    checkpoint_json);
  return nlohmann::json{
                        {"replica_merge_id", checkpoint.replica_merge_id},
                        {"status", "skipped"},
                        {"reason", "protected_plane"},
                        {"accepted", 0},
                        {"review", 0},
                        {"rejected", 0},
                        {"checkpoint", checkpoint_json},
                        };
}

unsigned long long KnowledgeStore::GetAvailableSpace() const {

  if (!std::filesystem::exists(repository_->path())) {
    throw std::filesystem::filesystem_error("Path does not exist",
                                            std::make_error_code(std::errc::no_such_file_or_directory));
  }

  std::filesystem::space_info i = std::filesystem::space(repository_->path());
  return i.available;
}

void KnowledgeStore::MarkAsUsedHeadImpl(const std::string &knowledge_id) {
  if (knowledge_id.empty())
    return;
  repository_->MergeJson(
      "heads:" + knowledge_id,
      nlohmann::json{{"updated_at_utc", std::time(nullptr)}});
}

nlohmann::json KnowledgeStore::ListReviewItems(const nlohmann::json& payload) const {
  const std::string status = payload.value("status", std::string("pending"));
  const int limit = std::max(1, std::min(200, payload.value("limit", 50)));
  nlohmann::json items = nlohmann::json::array();
  for (const auto& [key, item] : repository_->ScanJson("review_items:")) {
    if (item.value("status", std::string("pending")) != status) {
      continue;
    }
    items.push_back(item);
    if (static_cast<int>(items.size()) >= limit) {
      break;
    }
  }
  return nlohmann::json{{"items", items}, {"status", status}};
}

std::optional<KnowledgeStore::ProposalRecords> KnowledgeStore::AdmitProposal(
    const ClientSyncPlaneWriteGuard& guard, const nlohmann::json& overlay) const {
  ProposalRecords records;
  const auto admit = [&](const char* field, const char* type, auto& admitted) {
    for (const auto& item : overlay.value(field, nlohmann::json::array())) {
      if (!item.is_object()) {
        continue;
      }
      const bool block = std::string_view(type) == "kv_block";
      auto record = guard.AdmitWrite(type, block ? WithBlockId(item) : item);
      if (!record.has_value()) {
        return false;
      }
      admitted.push_back(std::move(*record));
    }
    return true;
  };
  return admit("proposed_blocks", "kv_block", records.first) &&
                 admit("proposed_relations", "kv_relation", records.second)
             ? std::optional(std::move(records))
             : std::nullopt;
}

int KnowledgeStore::WriteProposal(const ProposalRecords& records,
    rocksdb::WriteBatchWithIndex& pending) {
  for (const auto& block : records.first) {
    const auto result = WriteBlockRecord(block, &pending);
    if (result.value("status", "") == "version_conflict") {
      throw std::runtime_error("knowledge proposal block version changed");
    }
  }
  for (const auto& relation : records.second) {
    WriteRelationWithAccess(relation, nullptr, &pending);
  }
  return static_cast<int>(records.first.size() + records.second.size());
}

nlohmann::json KnowledgeStore::DecideReviewItem(
  const std::string& review_id,
  const nlohmann::json& payload) {
  const std::string action = payload.value("action", std::string{});
  static const std::set<std::string> kAllowedActions{
    "accept",
    "reject",
    "request-more-evidence",
    "needs_evidence",
  };
  if (kAllowedActions.find(action) == kAllowedActions.end()) {
    throw std::runtime_error("unsupported review action");
  }
  std::lock_guard lock(mutation_mutex_);
  const auto existing = repository_->GetJson("review_items:" + review_id);
  if (!existing.has_value()) {
    return nlohmann::json{{"error", "not_found"}, {"message", "review item not found"}};
  }
  auto item_json = *existing;
  const auto conflicts = item_json.value("conflicts", nlohmann::json::array());
  const auto overlay = conflicts.is_array() && !conflicts.empty() && conflicts.front().is_object()
                           ? conflicts.front()
                           : nlohmann::json::object();
  // All records of the proposal are checked before the first write.
  const ClientSyncPlaneWriteGuard guard(*repository_, payload);
  if (guard.active() &&
      overlay.value("plane_id", std::string{}) != payload.value("plane_id", std::string{})) {
    return Refused();
  }
  std::optional<ProposalRecords> records;
  if (action == "accept") {
    if (item_json.value("type", "") == "invalid_overlay") {
      return Refused();
    }
    records = AdmitProposal(guard, overlay);
    if (!records.has_value()) {
      return Refused();
    }
  }
  std::string new_status = action == "accept" ? "accepted" : action;
  if (action == "request-more-evidence") {
    new_status = "needs_evidence";
  }
  item_json["status"] = new_status;
  item_json["decision"] = nlohmann::json{
                                         {"action", action},
                                         {"reason", payload.value("reason", std::string{})},
                                         {"decided_at", UtcNow()},
                                         };
  rocksdb::WriteBatchWithIndex pending(rocksdb::BytewiseComparator(), 0, true);
  if (records) {
    WriteProposal(*records, pending);
  }
  pending.Put("review_items:" + review_id, item_json.dump());
  AppendEvent(
    "review." + new_status,
    {},
    {},
    nlohmann::json{{"review_id", review_id}, {"action", action}},
    &pending);
  repository_->Write(*pending.GetWriteBatch(), "decide knowledge review");
  return nlohmann::json{{"review_id", review_id}, {"status", new_status}, {"item", item_json}};
}

nlohmann::json KnowledgeStore::RunRepair(const nlohmann::json& payload) {
  const bool apply = payload.value("apply", false);
  const bool full_rebuild = payload.value("full_rebuild", payload.value("rebuild", false));
  constexpr std::size_t kPageSize = 1000;
  const auto max_findings = std::clamp<std::size_t>(
      payload.value("max_findings", std::size_t{1000}), 0, 10000);
  const std::set<std::string> allowed_tasks{
    "term_index",
    "acl_index",
    "relation_index",
    "capsule_index",
  };
  std::set<std::string> repair_tasks = allowed_tasks;
  if (payload.contains("tasks")) {
    if (!payload.at("tasks").is_array() || payload.at("tasks").empty()) {
      throw std::runtime_error("repair tasks must be a non-empty array");
    }
    repair_tasks.clear();
    for (const auto& task : payload.at("tasks")) {
      if (!task.is_string() || !allowed_tasks.contains(task.get<std::string>())) {
        throw std::runtime_error("unsupported repair task");
      }
      repair_tasks.insert(task.get<std::string>());
    }
  }
  const bool repair_terms = repair_tasks.contains("term_index");
  const bool repair_acl = repair_tasks.contains("acl_index");
  const bool repair_relations = repair_tasks.contains("relation_index");
  const bool repair_capsules = repair_tasks.contains("capsule_index");
  if (full_rebuild && !repair_terms) {
    throw std::runtime_error("full_rebuild requires the term_index repair task");
  }
  std::set<std::string> excluded_text_index_types;
  if (payload.contains("excluded_text_index_types")) {
    if (!payload.at("excluded_text_index_types").is_array() ||
        payload.at("excluded_text_index_types").size() > 256) {
      throw std::runtime_error("excluded_text_index_types must contain at most 256 entries");
    }
    for (const auto& item : payload.at("excluded_text_index_types")) {
      if (!item.is_string()) {
        throw std::runtime_error("excluded text-index types must be strings");
      }
      const auto type = item.get<std::string>();
      if (type.empty() || type.size() > 128 ||
          std::ranges::any_of(type, [](unsigned char value) {
            return value < 0x20 || value == 0x7f;
          })) {
        throw std::runtime_error("excluded text-index type is invalid");
      }
      excluded_text_index_types.insert(type);
    }
  }
  std::set<std::string> excluded_block_id_prefixes;
  if (payload.contains("excluded_block_id_prefixes")) {
    if (!payload.at("excluded_block_id_prefixes").is_array() ||
        payload.at("excluded_block_id_prefixes").size() > 256) {
      throw std::runtime_error("excluded_block_id_prefixes must contain at most 256 entries");
    }
    for (const auto& item : payload.at("excluded_block_id_prefixes")) {
      if (!item.is_string()) {
        throw std::runtime_error("excluded block-id prefixes must be strings");
      }
      const auto prefix = item.get<std::string>();
      if (prefix.empty() || prefix.size() > 512 ||
          std::ranges::any_of(prefix, [](unsigned char value) {
            return value < 0x20 || value == 0x7f || value == 0xff;
          })) {
        throw std::runtime_error("excluded block-id prefix is invalid");
      }
      excluded_block_id_prefixes.insert(prefix);
    }
  }
  if ((!excluded_text_index_types.empty() || !excluded_block_id_prefixes.empty()) &&
      (!repair_terms || !full_rebuild)) {
    throw std::runtime_error(
      "term-index exclusions require a full term_index rebuild");
  }
  std::vector<std::string> excluded_block_storage_prefixes;
  excluded_block_storage_prefixes.reserve(excluded_block_id_prefixes.size());
  for (const auto& prefix : excluded_block_id_prefixes) {
    excluded_block_storage_prefixes.push_back("blocks:" + prefix);
  }
  nlohmann::json findings = nlohmann::json::array();
  std::size_t finding_count = 0;
  const auto add_finding = [&](const std::string& severity,
                               const std::string& type,
                               const std::string& block_id,
                               const std::string& relation_id,
                               const std::string& action) {
    ++finding_count;
    if (findings.size() >= max_findings) {
      return;
    }
    naim::knowledge::RepairFinding finding;
    finding.finding_id = NewId("repair");
    finding.severity = severity;
    finding.type = type;
    finding.block_id = block_id;
    finding.relation_id = relation_id;
    finding.event_seq = LatestEventSequence();
    finding.repair_action = action;
    finding.created_at = UtcNow();
    findings.push_back(naim::knowledge::KnowledgeJsonCodec::ToJson(finding));
  };

  rocksdb::WriteBatch batch;
  const auto flush_batch = [&](const std::string& action) {
    if (apply && batch.Count() > 0) {
      repository_->Write(batch, action);
      batch.Clear();
    }
  };

  bool term_range_cleared = false;
  const std::string term_cleanup_strategy =
      full_rebuild ? "range_tombstone" : "none";
  if (full_rebuild) {
    if (apply) {
      batch.DeleteRange("terms:", "terms;");
      flush_batch("clear term index range");
      term_range_cleared = true;
    }
  }

  if (apply && repair_acl) {
    // Older runtimes copied the complete canonical block into ACL values.
    // Rewrite those values in-place so repair also migrates legacy indexes to
    // the compact reference representation used by new writes.
    std::string start_after;
    while (true) {
      const auto rows = repository_->ScanRawPage("acl:", start_after, kPageSize);
      if (rows.empty()) {
        break;
      }
      for (const auto& [key, value] : rows) {
        const auto parsed = nlohmann::json::parse(value, nullptr, false);
        if (!parsed.is_object()) {
          continue;
        }
        const std::string block_id = parsed.value("block_id", std::string{});
        if (!block_id.empty() && (parsed.size() != 1 || value.size() > 256)) {
          batch.Put(key, nlohmann::json{{"block_id", block_id}}.dump());
        }
      }
      flush_batch("repair ACL index page");
      start_after = rows.back().first;
      if (rows.size() < kPageSize) {
        break;
      }
    }
  }

  std::size_t scanned_blocks = 0;
  std::string block_cursor;
  while (repair_terms || repair_acl) {
    const auto blocks = repository_->ScanJsonPage("blocks:", block_cursor, kPageSize);
    if (blocks.empty()) {
      break;
    }
    scanned_blocks += blocks.size();
    std::string excluded_range_cursor;
    for (const auto& [key, block] : blocks) {
      const auto excluded_prefix = std::ranges::find_if(
        excluded_block_storage_prefixes,
        [&](const std::string& prefix) { return key.starts_with(prefix); });
      if (excluded_prefix != excluded_block_storage_prefixes.end()) {
        excluded_range_cursor = *excluded_prefix + static_cast<char>(0xff);
        break;
      }
      if (IsDeletedRecord(block)) {
        continue;
      }
      const std::string block_id = block.value("block_id", std::string{});
      if (block_id.empty()) {
        continue;
      }
      if (repair_terms) {
        const bool should_index =
          KnowledgeTextProcessor::ShouldIndexTerms(block) &&
          !excluded_text_index_types.contains(block.value("type", std::string("note")));
        const auto terms = should_index
          ? KnowledgeTextProcessor::TermsForBlock(block)
          : std::vector<std::string>{};
        bool has_any_term = !should_index || terms.empty();
        if (!full_rebuild && should_index) {
          for (const auto& term : terms) {
            if (repository_->GetRaw("terms:" + term + ":" + block_id).has_value()) {
              has_any_term = true;
              break;
            }
          }
        }
        if (should_index && (full_rebuild || !has_any_term)) {
          add_finding("warning", "stale_text_index", block_id, "",
                      apply ? "applied" : "queued");
          if (apply) {
            KnowledgeTextProcessor::IndexTerms(batch, block, terms);
          }
        }
      }
      if (repair_acl) {
        for (const auto& scope_id : block.value("scope_ids", nlohmann::json::array())) {
          if (!scope_id.is_string()) {
            continue;
          }
          const std::string acl_key = "acl:" + scope_id.get<std::string>() + ":" + block_id;
          if (!repository_->GetJson(acl_key).has_value()) {
            add_finding("error", "acl_index_missing", block_id, "",
                        apply ? "applied" : "queued");
            if (apply) {
              batch.Put(acl_key, nlohmann::json{{"block_id", block_id}}.dump());
            }
          }
        }
      }
    }
    flush_batch("repair block index page");
    block_cursor = excluded_range_cursor.empty()
      ? blocks.back().first
      : excluded_range_cursor;
    if (excluded_range_cursor.empty() && blocks.size() < kPageSize) {
      break;
    }
  }

  std::size_t scanned_relations = 0;
  std::string relation_cursor;
  while (repair_relations) {
    const auto relations = repository_->ScanJsonPage("edges_out:", relation_cursor, kPageSize);
    if (relations.empty()) {
      break;
    }
    scanned_relations += relations.size();
    for (const auto& [key, relation] : relations) {
      const std::string from = relation.value("from_block_id", std::string{});
      const std::string to = relation.value("to_block_id", std::string{});
      const std::string type = relation.value("type", std::string{});
      const std::string relation_id = relation.value("relation_id", std::string{});
      if (ReadBlock(from).contains("error") || ReadBlock(to).contains("error")) {
        add_finding("error", "edge_missing_block", from, relation_id, "manual_review");
      }
      const std::string inverse_key =
          "edges_in:" + to + ":" + type + ":" + from + ":" + relation_id;
      if (!repository_->GetJson(inverse_key).has_value()) {
        add_finding("error", "edge_symmetry_missing", from, relation_id,
                    apply ? "applied" : "queued");
        if (apply) {
          batch.Put(inverse_key, relation.dump());
        }
      }
      const std::string primary_key = "relations:" + relation_id;
      const auto current_primary = repository_->GetRaw(primary_key);
      if (!relation_id.empty() && current_primary != std::optional<std::string>(key)) {
        add_finding("warning", "relation_primary_index_missing", from, relation_id,
                    apply ? "applied" : "queued");
        if (apply) {
          batch.Put(primary_key, key);
        }
      }
    }
    flush_batch("repair relation index page");
    relation_cursor = relations.back().first;
    if (relations.size() < kPageSize) {
      break;
    }
  }

  std::size_t scanned_capsules = 0;
  std::string capsule_cursor;
  while (repair_capsules) {
    const auto capsules = repository_->ScanJsonPage("capsules:", capsule_cursor, kPageSize);
    if (capsules.empty()) {
      break;
    }
    scanned_capsules += capsules.size();
    for (const auto& [key, manifest] : capsules) {
      const std::string capsule_id = manifest.value("capsule_id", std::string{});
      for (const auto& item : manifest.value("included", nlohmann::json::array())) {
        const std::string block_id =
            item.is_string() ? item.get<std::string>() : item.value("block_id", std::string{});
        if (block_id.empty()) {
          continue;
        }
        if (ReadBlock(block_id).contains("error")) {
          add_finding("error", "missing_capsule_member", block_id, "", "manual_review");
        }
        const std::string member_key = "capsule_members:" + capsule_id + ":" + block_id;
        if (!repository_->GetJson(member_key).has_value()) {
          add_finding("warning", "capsule_membership_index_missing", block_id, "",
                      apply ? "applied" : "queued");
          if (apply) {
            batch.Put(member_key, manifest.dump());
          }
        }
      }
    }
    flush_batch("repair capsule index page");
    capsule_cursor = capsules.back().first;
    if (capsules.size() < kPageSize) {
      break;
    }
  }
  flush_batch("apply final repair batch");

  const std::string report_id = NewId("rr");
  const nlohmann::json report{
                              {"report_id", report_id},
                              {"status", finding_count == 0 ? "clean" : "findings"},
                              {"findings", findings},
                              {"finding_count", finding_count},
                              {"findings_truncated", finding_count > findings.size()},
                              {"term_cleanup_strategy", term_cleanup_strategy},
                              {"term_range_cleared", term_range_cleared},
                              {"tasks", repair_tasks},
                              {"excluded_text_index_types", excluded_text_index_types},
                              {"excluded_block_id_prefixes", excluded_block_id_prefixes},
                              {"scanned_blocks", scanned_blocks},
                              {"scanned_relations", scanned_relations},
                              {"scanned_capsules", scanned_capsules},
                              {"created_at", UtcNow()},
                              };
  naim::knowledge::KnowledgeSequence sequence = LatestEventSequence();
  if (apply) {
    repository_->PutJson("repair_reports:" + report_id, report);
    sequence = AppendEvent(
        "repair.completed",
        {},
        {},
        nlohmann::json{{"report_id", report_id}, {"finding_count", finding_count}});
  }
  return nlohmann::json{
                        {"report_id", report_id},
                        {"status", finding_count == 0 ? "clean" : "findings"},
                        {"findings", findings},
                        {"finding_count", finding_count},
                        {"findings_truncated", finding_count > findings.size()},
                        {"term_cleanup_strategy", term_cleanup_strategy},
                        {"term_range_cleared", term_range_cleared},
                        {"tasks", repair_tasks},
                        {"excluded_text_index_types", excluded_text_index_types},
                        {"excluded_block_id_prefixes", excluded_block_id_prefixes},
                        {"scanned_blocks", scanned_blocks},
                        {"scanned_relations", scanned_relations},
                        {"scanned_capsules", scanned_capsules},
                        {"event_sequence", sequence},
                        {"index_epoch", "idx_" + std::to_string(LatestEventSequence())},
                        };
}

nlohmann::json KnowledgeStore::MarkdownExport(const nlohmann::json& payload) const {
  std::vector<std::string> requested_scopes;
  if (payload.contains("scope_ids")) {
    requested_scopes = JsonStringArray(payload.at("scope_ids"));
  }
  const bool strict = payload.value("strict", false);
  const auto limit = std::clamp<std::size_t>(
      payload.value("limit", std::size_t{32}), 1, 100);
  const auto max_output_bytes = std::clamp<std::size_t>(
      payload.value("max_output_bytes", std::size_t{16U * 1024U * 1024U}),
      1024U,
      64U * 1024U * 1024U);
  std::string cursor = payload.value("start_after", std::string{});
  nlohmann::json files = nlohmann::json::array();
  nlohmann::json warnings = nlohmann::json::array();
  std::size_t scanned = 0;
  std::size_t output_bytes = 0;
  bool complete = false;
  bool output_limit_reached = false;
  while (scanned < limit) {
    const auto rows = repository_->ScanJsonPage("blocks:", cursor, 1);
    if (rows.empty()) {
      complete = true;
      break;
    }
    const auto& key = rows.front().first;
    const auto& block = rows.front().second;
    if (IsDeletedRecord(block)) {
      cursor = key;
      ++scanned;
      continue;
    }
    const auto scope_ids = block.value("scope_ids", nlohmann::json::array());
    if (!ScopeAllowed(scope_ids, requested_scopes)) {
      warnings.push_back(nlohmann::json{
                                        {"warning", "restricted_export_skipped"},
                                        });
      cursor = key;
      ++scanned;
      continue;
    }
    const std::string block_id = block.value("block_id", std::string{});
    const std::string title =
      block.value("title", block.value("knowledge_id", std::string("Knowledge Note")));
    std::string slug = NormalizeTerm(title);
    std::replace(slug.begin(), slug.end(), ' ', '-');
    if (slug.empty()) slug = "note";
    // A name must stay unique even across separately exported pages.
    slug.resize(std::min<std::size_t>(slug.size(), 160));
    slug += "-" + naim::ComputeSha256Hex(block_id).substr(0, 24);
    nlohmann::json related = nlohmann::json::array();
    std::ostringstream link_section;
    for (const auto &relation :
         Neighbors(block_id, payload)
             .value("neighbors", nlohmann::json::array())) {
      const std::string other =
        relation.value("from_block_id", std::string{}) == block_id
          ? relation.value("to_block_id", std::string{})
          : relation.value("from_block_id", std::string{});
      const auto related_block = repository_->GetJson("blocks:" + other);
      if (!related_block.has_value() || IsDeletedRecord(*related_block)) {
        continue;
      }
      const auto related_title = related_block->value(
        "title", related_block->value("knowledge_id", std::string{}));
      related.push_back("[[" + related_title + "]]");
      link_section << "- [[" << MarkdownEscape(related_title) << "]]";
      const std::string type = relation.value("type", std::string{});
      if (!type.empty()) {
        link_section << " (" << MarkdownEscape(type) << ")";
      }
      link_section << "\n";
    }
    std::ostringstream markdown;
    markdown << "---\n"
             << "type: " << block.value("type", std::string("knowledge")) << "\n"
             << "status: generated\n"
             << "knowledge_id: " << block.value("knowledge_id", std::string{}) << "\n"
             << "block_id: " << block_id << "\n"
             << "version_id: " << block.value("version_id", std::string{}) << "\n"
             << "content_hash: " << block.value("content_hash", std::string{}) << "\n"
             << "scope_ids: " << scope_ids.dump() << "\n"
             << "source_ids: " << block.value("source_ids", nlohmann::json::array()).dump() << "\n"
             << "aliases: " << block.value("payload", nlohmann::json::object())
                                 .value("aliases", nlohmann::json::array())
                                 .dump()
             << "\n"
             << "related: " << related.dump() << "\n"
             << "---\n\n"
             << "# " << MarkdownEscape(title) << "\n\n"
             << MarkdownEscape(block.value("body", std::string{})) << "\n";
    if (!related.empty()) {
      markdown << "\n## Related\n\n" << link_section.str();
    }
    auto file = nlohmann::json{
      {"path", slug + ".md"},
      {"block_id", block_id},
      {"content", markdown.str()},
    };
    const auto file_bytes = file.dump().size();
    if (!files.empty() && output_bytes + file_bytes > max_output_bytes) {
      output_limit_reached = true;
      break;
    }
    if (file_bytes > max_output_bytes) {
      output_limit_reached = true;
    }
    output_bytes += file_bytes;
    files.push_back(std::move(file));
    cursor = key;
    ++scanned;
  }
  const auto status = strict && !warnings.empty() ? "rejected" : "generated";
  nlohmann::json result{
    {"files", files},
    {"warnings", warnings},
    {"status", status},
    {"limit", limit},
    {"max_output_bytes", max_output_bytes},
    {"output_bytes", output_bytes},
    {"output_limit_reached", output_limit_reached},
    {"scanned", scanned},
    {"next_cursor", cursor},
    {"complete", complete},
  };
  if (strict && !warnings.empty()) {
    return result;
  }
  return result;
}

nlohmann::json KnowledgeStore::MarkdownImport(const nlohmann::json& payload) {
  const std::string plane_id = payload.value("plane_id", std::string("markdown-import"));
  const std::string capsule_id = payload.value("capsule_id", std::string("markdown-import"));
  nlohmann::json accepted_for_review = nlohmann::json::array();
  nlohmann::json rejected = nlohmann::json::array();
  for (const auto& file : payload.value("files", nlohmann::json::array())) {
    if (!file.is_object()) {
      rejected.push_back(nlohmann::json{{"reason", "malformed_file"}});
      continue;
    }
    const std::string content = file.value("content", std::string{});
    if (content.empty()) {
      rejected.push_back(nlohmann::json{{"path", file.value("path", std::string{})}, {"reason", "empty_content"}});
      continue;
    }
    nlohmann::json frontmatter = nlohmann::json::object();
    std::string body = content;
    if (content.rfind("---\n", 0) == 0) {
      const std::size_t end = content.find("\n---", 4);
      if (end != std::string::npos) {
        std::istringstream fm(content.substr(4, end - 4));
        std::string line;
        while (std::getline(fm, line)) {
          const std::size_t colon = line.find(':');
          if (colon == std::string::npos) {
            continue;
          }
          std::string key = line.substr(0, colon);
          std::string value = line.substr(colon + 1);
          value.erase(value.begin(), std::find_if(value.begin(), value.end(), [](unsigned char ch) {
                        return std::isspace(ch) == 0;
                      }));
          auto parsed = nlohmann::json::parse(value, nullptr, false);
          frontmatter[key] = parsed.is_discarded() ? nlohmann::json(value) : parsed;
        }
        body = content.substr(end + 4);
      }
    }
    std::string title = file.value("title", std::string{});
    if (title.empty()) {
      std::istringstream input(body);
      std::string line;
      while (std::getline(input, line)) {
        if (line.rfind("# ", 0) == 0) {
          title = line.substr(2);
          break;
        }
      }
    }
    if (title.empty()) {
      title = file.value("path", std::string("Imported Markdown"));
    }
    const std::string knowledge_id = frontmatter.value(
      "knowledge_id",
      "markdown." + naim::ComputeSha256Hex(title).substr(0, 16));
    nlohmann::json proposal{
                                                     {"plane_id", plane_id},
                                                     {"capsule_id", capsule_id},
                                                     {"change_type", "markdown_import"},
                                                     {"confidence", 0.4},
                                                     {"proposed_blocks",
                                                      nlohmann::json::array({nlohmann::json{
                                                                                            {"knowledge_id", knowledge_id},
                                                                                            {"title", title},
                                                                                            {"body", body},
                                                                                            {"scope_ids", file.value("scope_ids", frontmatter.value("scope_ids", nlohmann::json::array()))},
                                                                                            {"source_ids", frontmatter.value(
                                                                                                             "source_ids",
                                                                                                             nlohmann::json::array({file.value("path", std::string{})}))},
                                                                                            {"payload",
                                                                                             nlohmann::json{
                                                                                               {"aliases", frontmatter.value("aliases", nlohmann::json::array())},
                                                                                               {"related", frontmatter.value("related", nlohmann::json::array())},
                                                                                               {"import_frontmatter", frontmatter},
                                                                                               }},
                                                                                            }})},
                                                     {"rationale", "Imported Markdown is treated as a proposal, not canonical truth."},
                                                     };
    proposal.update(PlaneLimit(payload));
    accepted_for_review.push_back(WriteOverlay(proposal));
  }
  AppendEvent(
    "markdown.import.proposed",
    {},
    {},
    nlohmann::json{{"accepted", accepted_for_review.size()}, {"rejected", rejected.size()}});
  return nlohmann::json{
                        {"accepted_for_review", accepted_for_review},
                        {"rejected", rejected},
                        {"status", "proposed"},
                        };
}

bool KnowledgeStore::IsDeletedRecord(const nlohmann::json& value) {
  return value.value("deleted", false) ||
         value.value("status", std::string{}) == "deleted" ||
         value.value("tombstone", false);
}

void KnowledgeStore::BuildCatalogKnowledgeIndex() {
  if (repository_->GetRaw("meta:catalog_knowledge_index_version").value_or("") == "1") {
    return;
  }
  std::string cursor;
  while (true) {
    const auto rows = repository_->ScanJsonPage("catalog_objects:", cursor, 256);
    if (rows.empty()) break;
    rocksdb::WriteBatch batch;
    for (const auto& [key, object] : rows) {
      const auto knowledge_id = object.value("knowledge_id", nlohmann::json());
      if (knowledge_id.is_string() && !knowledge_id.get<std::string>().empty()) {
        const auto object_id = key.substr(std::string("catalog_objects:").size());
        batch.Put("catalog_knowledge:" + knowledge_id.get<std::string>() + ":" + object_id,
                  nlohmann::json{{"object_id", object_id}, {"knowledge_id", knowledge_id}}.dump());
      }
    }
    if (batch.Count() > 0) repository_->Write(batch, "build catalog knowledge index");
    cursor = rows.back().first;
  }
  repository_->PutRaw("meta:catalog_knowledge_index_version", "1");
}

nlohmann::json KnowledgeStore::CatalogUpsert(const nlohmann::json& payload) {
  const std::string object_id = payload.value("object_id", std::string{});
  if (object_id.empty()) {
    throw std::runtime_error("object_id is required");
  }
  const std::string shard_id = payload.value("shard_id", std::string(KnowledgeStoreKeys::kDefaultShardId));
  auto object = payload;
  object["object_id"] = object_id;
  object["shard_id"] = shard_id;
  object["updated_at"] = UtcNow();
  rocksdb::WriteBatch batch;
  // A new version of an object replaces the old one: its old terms and its
  // old knowledge id index go.
  if (const auto previous = repository_->GetJson("catalog_objects:" + object_id);
      previous.has_value()) {
    for (const auto& hint : previous->value("hints", nlohmann::json::array())) {
      const std::string term =
          NormalizeTerm(hint.is_string() ? hint.get<std::string>() : hint.dump());
      if (!term.empty()) batch.Delete("catalog_terms:" + term + ":" + object_id);
    }
    if (previous->value("knowledge_id", nlohmann::json()).is_string()) {
      batch.Delete("catalog_knowledge:" + previous->at("knowledge_id").get<std::string>() + ":" +
                   object_id);
    }
  }
  // The catalog index of the knowledge ids: the structure scan reads it to
  // find blocks that no catalog object names.
  if (const auto knowledge_id = payload.value("knowledge_id", nlohmann::json());
      knowledge_id.is_string() && !knowledge_id.get<std::string>().empty()) {
    batch.Put("catalog_knowledge:" + knowledge_id.get<std::string>() + ":" + object_id,
              nlohmann::json{{"object_id", object_id}, {"knowledge_id", knowledge_id}}.dump());
  }
  batch.Put("catalog_objects:" + object_id, object.dump());
  for (const auto& hint : payload.value("hints", nlohmann::json::array())) {
    const std::string term = NormalizeTerm(hint.is_string() ? hint.get<std::string>() : hint.dump());
    if (!term.empty()) {
      batch.Put("catalog_terms:" + term + ":" + object_id, object.dump());
    }
  }
  for (const auto& edge : payload.value("boundary_edges", nlohmann::json::array())) {
    if (!edge.is_object()) {
      continue;
    }
    const std::string edge_id = edge.value("edge_id", NewId("bedge"));
    auto edge_record = edge;
    edge_record["edge_id"] = edge_id;
    edge_record["updated_at"] = UtcNow();
    batch.Put("catalog_boundary_edges:" + edge_id, edge_record.dump());
  }
  if (payload.contains("shard_health") && payload.at("shard_health").is_object()) {
    auto health = payload.at("shard_health");
    health["shard_id"] = shard_id;
    health["updated_at"] = UtcNow();
    batch.Put("shard_health:" + shard_id, health.dump());
  }
  repository_->Write(batch, "write catalog");
  return nlohmann::json{{"object_id", object_id}, {"shard_id", shard_id}, {"status", "stored"}};
}

nlohmann::json KnowledgeStore::CatalogQuery(const nlohmann::json& payload) const {
  const std::lock_guard lock(mutation_mutex_);
  const std::string term = NormalizeTerm(payload.value("term", std::string{}));
  auto requested_scopes =
      JsonStringArray(payload.value("scope_ids", nlohmann::json::array()));
  const auto scope = payload.value("scope_id", std::string{});
  if (!scope.empty())
    requested_scopes.push_back(scope);
  const auto limit = std::clamp(payload.value("limit", 50), 1, 200);
  const auto view = repository_->CreateReadView();
  KnowledgeIndexLinks::View derived(*index_links_, *view);
  std::map<std::string, nlohmann::json> candidates;
  const auto add = [&](const nlohmann::json &object) {
    const auto id = object.value("object_id", std::string{});
    if (id.empty() || candidates.contains(id) ||
        candidates.size() >= static_cast<std::size_t>(limit))
      return;
    if (!ScopeAllowed(object.value("scope_ids", nlohmann::json::array()),
                      requested_scopes))
      return;
    // Preserve manual records in storage and expose only routing fields. Nested
    // catalog metadata can contain unrelated boundary endpoints.
    nlohmann::json candidate{{"object_id", id}};
    for (const auto *key : {"knowledge_id", "scope_ids", "origin"})
      if (object.contains(key))
        candidate[key] = object.at(key);
    const auto shard_id = object.value(
        "shard_id", std::string(KnowledgeStoreKeys::kDefaultShardId));
    candidate["shard_id"] = shard_id;
    candidate["stale_hint"] = false;
    candidate["shard_status"] =
        view->GetJson("shard_health:" + shard_id)
            .value_or(nlohmann::json{{"status", "unknown"}})
            .value("status", "unknown");
    candidates[id] = std::move(candidate);
  };
  std::string cursor;
  std::size_t scanned = 0;
  bool complete = true;
  while (candidates.size() < static_cast<std::size_t>(limit) &&
         scanned < 50000) {
    const auto rows = view->ScanJsonPage("catalog_terms:", cursor, 128);
    for (const auto &[key, object] : rows) {
      cursor = key;
      ++scanned;
      if (term.empty() || key.find(term) != std::string::npos) {
        const auto block =
            view->GetJson("blocks:" + object.value("object_id", ""));
        if (!block || GraphBlockVisible(*block, payload))
          add(object);
      }
      if (candidates.size() >= static_cast<std::size_t>(limit) ||
          scanned >= 50000)
        break;
    }
    if (rows.size() < 128)
      break;
    if (candidates.size() >= static_cast<std::size_t>(limit) ||
        scanned >= 50000)
      complete = false;
  }
  // Use the bounded text index to locate source or target metadata, then the
  // shared projection to prove the explicit link and authorize both endpoints.
  auto query = payload;
  query["query"] = payload.value("term", std::string{});
  query["limit"] = 100;
  query["include_relations"] = false;
  query.erase("_retrieval_trace");
  std::size_t remaining_reads = 50000;
  const auto search = Search(query);
  if (search.at("results").size() >= 100)
    complete = false;
  for (const auto &match : search.at("results")) {
    if (!match.value("mode", std::string{}).empty())
      continue;
    const auto block = view->GetJson("blocks:" + match.value("block_id", ""));
    if (!block || !GraphBlockVisible(*block, payload))
      continue;
    for (const auto &edge :
         derived.Neighbors(*block, remaining_reads, complete)) {
      const auto source =
          view->GetJson("blocks:" + edge.value("from_block_id", ""));
      const auto target =
          view->GetJson("blocks:" + edge.value("to_block_id", ""));
      if (!source || !target || !GraphBlockVisible(*source, payload) ||
          !GraphBlockVisible(*target, payload))
        continue;
      for (const auto *item : {&*source, &*target}) {
        const auto id = item->value("block_id", std::string{});
        const auto manual = view->GetJson("catalog_objects:" + id);
        add(manual.value_or(nlohmann::json{
            {"object_id", id},
            {"knowledge_id", item->value("knowledge_id", "")},
            {"shard_id", std::string(KnowledgeStoreKeys::kDefaultShardId)},
            {"scope_ids", item->value("scope_ids", nlohmann::json::array())},
            {"origin", "index_payload"}}));
        if (candidates.size() >= static_cast<std::size_t>(limit))
          break;
      }
      if (candidates.size() >= static_cast<std::size_t>(limit)) {
        complete = false;
        break;
      }
    }
    if (candidates.size() >= static_cast<std::size_t>(limit))
      break;
  }
  nlohmann::json result = nlohmann::json::array();
  for (auto &[id, candidate] : candidates) {
    (void)id;
    result.push_back(std::move(candidate));
  }
  return {{"candidates", result},
          {"status", "ok"},
          {"complete", complete},
          {"index_links", derived.Status()}};
}

nlohmann::json KnowledgeStore::QueryRoute(const nlohmann::json& payload) const {
  auto query = payload;
  query["term"] = payload.value("query", payload.value("term", std::string{}));
  const auto catalog = CatalogQuery(query);
  std::map<std::string, nlohmann::json> shard_requests;
  nlohmann::json redacted = nlohmann::json::array();
  nlohmann::json warnings = nlohmann::json::array();
  const auto index_status = catalog.at("index_links");
  if (index_status.value("state", "") != "ready")
    warnings.push_back({{"warning", "index_links_unavailable"}});
  if (!catalog.value("complete", true))
    warnings.push_back({{"warning", "candidate_limit"}});
  for (const auto& candidate : catalog.value("candidates", nlohmann::json::array())) {
    if (candidate.value("mode", std::string{}) == "redacted") {
      redacted.push_back(candidate);
      continue;
    }
    const std::string shard_id = candidate.value("shard_id", std::string(KnowledgeStoreKeys::kDefaultShardId));
    const auto health = repository_->GetJson("shard_health:" + shard_id);
    const std::string shard_status =
      health.value_or(nlohmann::json{{"status", "unknown"}}).value("status", "unknown");
    if (shard_status == "failed" || shard_status == "offline") {
      warnings.push_back(nlohmann::json{{"shard_id", shard_id}, {"warning", "partial_failure"}});
      continue;
    }
    auto& request = shard_requests[shard_id];
    request["shard_id"] = shard_id;
    request["object_ids"].push_back(candidate.value("object_id", std::string{}));
    request["scope_ids"] = payload.value("scope_ids", nlohmann::json::array());
  }
  nlohmann::json requests = nlohmann::json::array();
  for (auto& [shard_id, request] : shard_requests) {
    requests.push_back(request);
  }
  return nlohmann::json{
      {"status", "planned"},        {"index_links", index_status},
      {"shard_requests", requests}, {"redacted", redacted},
      {"warnings", warnings},       {"partial", !warnings.empty()},
  };
}

nlohmann::json KnowledgeStore::ClientSyncExport(const nlohmann::json& payload) const {
  std::vector<std::string> requested_scopes;
  if (payload.contains("scope_ids") && payload.at("scope_ids").is_array()) {
    requested_scopes = JsonStringArray(payload.at("scope_ids"));
  }
  const bool include_blocks = payload.value("include_blocks", true);
  const bool include_relations = payload.value("include_relations", true);
  const auto limit = std::clamp<std::size_t>(
      payload.value("limit", std::size_t{500}), 1, 1000);
  ClientSyncPlaneFilter plane_filter(*repository_, payload);
  // The key of a row names a record. The cursor of a limited export is
  // encrypted, because the last row of a page can be a hidden record.
  const auto start_after = [&](const char* field, const std::string& kind) {
    const auto cursor = payload.value(field, std::string{});
    return plane_filter.active()
               ? ClientSyncDecodeCursor(cursor, plane_filter.CursorScope(), kind)
                     .value("after", std::string{})
               : cursor;
  };

  nlohmann::json blocks = nlohmann::json::array();
  std::vector<std::pair<std::string, nlohmann::json>> block_rows;
  if (include_blocks) {
    block_rows = repository_->ScanJsonPage(
        "blocks:", start_after("block_start_after", "blocks"), limit);
    for (const auto& [key, block] : block_rows) {
      (void)key;
      if (!ScopeAllowed(block.value("scope_ids", nlohmann::json::array()), requested_scopes) ||
          !plane_filter.BlockVisible(block)) {
        continue;
      }
      nlohmann::json item = block;
      item["_sync_hash"] = JsonPayloadHash(block);
      blocks.push_back(item);
    }
  }

  nlohmann::json relations = nlohmann::json::array();
  std::vector<std::pair<std::string, nlohmann::json>> relation_rows;
  if (include_relations) {
    relation_rows = repository_->ScanJsonPage(
        "edges_out:", start_after("relation_start_after", "relations"), limit);
    for (const auto& [key, relation] : relation_rows) {
      (void)key;
      if (!plane_filter.RelationVisible(relation)) {
        continue;
      }
      nlohmann::json item = relation;
      item["_sync_hash"] = JsonPayloadHash(relation);
      relations.push_back(item);
    }
  }

  const auto next_cursor = [&](const auto& rows, const std::string& kind) {
    if (rows.empty() || !plane_filter.active()) {
      return rows.empty() ? std::string{} : rows.back().first;
    }
    return ClientSyncEncodeCursor({{"after", rows.back().first}}, plane_filter.CursorScope(),
                                  kind);
  };

  return nlohmann::json{
                        {"status", "ok"},
                        {"revision", nlohmann::json{{"latest_event_sequence", LatestEventSequence()}}},
                        {"limit", limit},
                        {"blocks", blocks},
                        {"relations", relations},
                        {"block_next_cursor", next_cursor(block_rows, "blocks")},
                        {"relation_next_cursor", next_cursor(relation_rows, "relations")},
                        {"blocks_complete", !include_blocks || block_rows.size() < limit},
                        {"relations_complete", !include_relations || relation_rows.size() < limit},
                        };
}

nlohmann::json KnowledgeStore::PushConflict(const nlohmann::json& write,
                                            const std::string& reason,
                                            const nlohmann::json& local_payload,
                                            const nlohmann::json& remote_payload) {
  const auto type = write.value("entity_type", std::string{});
  const auto entity_id = write.value("entity_id", std::string{});
  // The client refuses the record of another entity.
  const auto* id = type == "kv_block" ? "block_id" : "relation_id";
  const bool same = remote_payload.value(id, std::string{}) == entity_id;
  return {{"outbox_id", write.value("outbox_id", std::string{})},
          {"entity_type", type},
          {"entity_id", entity_id},
          {"operation", write.value("operation", std::string{"upsert"})},
          {"reason", reason},
          {"local_payload", local_payload},
          {"remote_payload", same ? remote_payload : nlohmann::json::object()}};
}

nlohmann::json KnowledgeStore::ClientSyncPush(const nlohmann::json& payload) {
  const ClientSyncPlaneWriteGuard write_guard(*repository_, payload);
  // The check of a write and the write are one step for other writers.
  std::lock_guard lock(mutation_mutex_);
  // One write that the store cannot do must not hide the result of the others.
  const ClientSyncWriteCheck write_check(*repository_);
  write_check.RequireFields(payload);
  nlohmann::json accepted = nlohmann::json::array();
  nlohmann::json conflicts = nlohmann::json::array();
  for (const auto& write : payload.value("writes", nlohmann::json::array())) {
    if (!write.is_object()) {
      continue;
    }
    const std::string outbox_id = write.value("outbox_id", std::string{});
    const std::string entity_type = write.value("entity_type", std::string{});
    const std::string entity_id = write.value("entity_id", std::string{});
    const std::string operation = write.value("operation", std::string{"upsert"});
    const std::string base_hash = write.value("base_hash", std::string{});
    const auto admitted = write_guard.Admit(write);
    if (!admitted.has_value()) {
      conflicts.push_back(ClientSyncPlaneWriteGuard::Refusal(write));
      continue;
    }
    if (operation == "delete" && entity_id.empty()) {
      conflicts.push_back(PushConflict(write, "invalid_write", nlohmann::json::object(),
                                       nlohmann::json::object()));
      continue;
    }
    const nlohmann::json& local_payload = *admitted;

    if (entity_type == "kv_block") {
      const auto remote = repository_->GetJson("blocks:" + entity_id);
      const std::string remote_hash = remote.has_value() ? JsonPayloadHash(*remote) : std::string{};
      if (!base_hash.empty() && remote.has_value() && remote_hash != base_hash) {
        conflicts.push_back(nlohmann::json{
                                           {"outbox_id", outbox_id},
                                           {"entity_type", entity_type},
                                           {"entity_id", entity_id},
                                           {"operation", operation},
                                           {"reason", "remote_changed"},
                                           {"local_payload", local_payload},
                                           {"remote_payload", *remote},
                                           });
        continue;
      }
      if (operation == "delete") {
        if (!remote.has_value() || IsDeletedRecord(*remote)) {
          accepted.push_back(outbox_id);
          continue;
        }
        const auto result = DeleteBlock(
          entity_id,
          nlohmann::json{
            {"reason", "client sync delete"},
            {"deleted_by", "maglev-client-sync"},
          });
        if (result.value("status", std::string{}) == "deleted") {
          accepted.push_back(outbox_id);
          continue;
        }
        conflicts.push_back(nlohmann::json{
                                           {"outbox_id", outbox_id},
                                           {"entity_type", entity_type},
                                           {"entity_id", entity_id},
                                           {"operation", operation},
                                           {"reason", "delete_failed"},
                                           {"local_payload", local_payload},
                                           {"remote_payload", *remote},
                                           });
        continue;
      }
      const auto fault = write_check.BlockFault(local_payload);
      const bool written = !fault.has_value() &&
          WriteBlockRecord(WithBlockId(local_payload)).value("status", std::string{}) !=
              "version_conflict";
      if (!written) {
        conflicts.push_back(PushConflict(write, fault.value_or("version_conflict"), local_payload,
                                         remote.value_or(nlohmann::json::object())));
        continue;
      }
      accepted.push_back(outbox_id);
      continue;
    }

    if (entity_type == "kv_relation") {
      if (operation == "delete") {
        const auto result = DeleteRelation(
          entity_id,
          nlohmann::json{
            {"reason", "client sync delete"},
            {"deleted_by", "maglev-client-sync"},
          });
        if (result.value("status", std::string{}) == "deleted" ||
            result.value("error", std::string{}) == "not_found") {
          accepted.push_back(outbox_id);
          continue;
        }
        conflicts.push_back(nlohmann::json{
                                           {"outbox_id", outbox_id},
                                           {"entity_type", entity_type},
                                           {"entity_id", entity_id},
                                           {"operation", operation},
                                           {"reason", "delete_failed"},
                                           {"local_payload", local_payload},
                                           {"remote_payload", nlohmann::json::object()},
                                           });
        continue;
      }
      if (write_check.RelationStored(local_payload)) {
        accepted.push_back(outbox_id);
        continue;
      }
      if (const auto fault = write_check.RelationFault(local_payload)) {
        const auto key = *fault == "relation_exists"
            ? repository_->GetRaw("relations:" + local_payload.value("relation_id", std::string{}))
            : std::nullopt;
        const auto stored = key.has_value() ? repository_->GetJson(*key) : std::nullopt;
        conflicts.push_back(PushConflict(write, *fault, local_payload,
                                         stored.value_or(nlohmann::json::object())));
        continue;
      }
      WriteRelationWithAccess(local_payload, nullptr);
      accepted.push_back(outbox_id);
    }
  }

  return nlohmann::json{
                        {"status", conflicts.empty() ? "ok" : "conflicts"},
                        {"accepted_outbox_ids", accepted},
                        {"conflicts", conflicts},
                        {"revision", nlohmann::json{{"latest_event_sequence", LatestEventSequence()}}},
                        };
}

std::pair<double, bool>
KnowledgeStore::RecalculationUsageIndexImpl(const nlohmann::json& blockHead,
                                            unsigned long long available_size,
                                            double alpha, double beta, double gamma,
                                            unsigned long long recomendet_size,
                                            bool use_extra_weight_by_type) const {

  double S_i = blockHead.value("size", 0ull);
  unsigned long long T_c = blockHead.value("created_at_utc", 0ull);
  unsigned long long T_u = blockHead.value("updated_at_utc", 0ull);

  time_t unix_now_time = time(0);

  unsigned long long dT_u = std::max(0ull, unix_now_time - T_u);
  unsigned long long dT_c = std::max(1ull, unix_now_time - T_c);

  double base_weight = (alpha * (S_i / recomendet_size) +
                        beta * (static_cast<double>(dT_u) / dT_c)) *
                       (recomendet_size / static_cast<double>(available_size));

  unsigned long long T_l = blockHead.value("expires_at_utc", 0ull);

  if (T_l > 0) {
    base_weight += std::max(0.0, static_cast<double>(unix_now_time - T_l)) * gamma;
  }

  if (use_extra_weight_by_type) {
    std::string type = repository_->GetJson("blocks:" + blockHead.value("head_block_id", std::string{}))->value("type", "");

    if (type.size()) {
      base_weight += getExtraWeightByType(type);
    }
  }

  return {base_weight, base_weight > 1.0};
}

nlohmann::json KnowledgeStore::RecalculationUsageIndexs() {

  const double alpha = 0.5;
  const double beta = 0.5;
  const double gamma = 0.5;

  unsigned long long recomendet_size = 10 * std::pow(1024, 3);
  if (auto json = repository_->GetJson("storage_options")) {
    recomendet_size = json->value("recommended_size_reserve", recomendet_size);
  }

  const unsigned long long available_size = GetAvailableSpace();

  // Obsolescence indexes only participate in emergency cleanup. Recalculating
  // every head while the configured reserve is already available wastes memory
  // and appends a head.updated event for every record without changing an
  // operational decision.
  if (available_size >= recomendet_size) {
    return nlohmann::json{
      {"status", "skipped"},
      {"reason", "sufficient_available_space"},
      {"available_size", available_size},
      {"recommended_size_reserve", recomendet_size},
      {"updated_heads", 0},
    };
  }

  bool extra_weigth = false;
  for ( const auto &[key, data] :repository_->ScanJson("weights_of_block_types")) {
    if (data.value("weight", 0) > 0) {
      extra_weigth = true;
      break;
    }
  }

  constexpr std::size_t kPageSize = 512;
  constexpr double kMinimumIndexChange = 0.01;
  std::string start_after;
  std::size_t scanned_heads = 0;
  std::size_t updated_heads = 0;
  while (true) {
    const auto heads = repository_->ScanJsonPage("heads:", start_after, kPageSize);
    if (heads.empty()) {
      break;
    }
    std::vector<std::pair<std::string, std::string>> candidates;
    candidates.reserve(heads.size());
    for (const auto& [key, blockHead] : heads) {
      auto [base_weight, pruno_flag] = RecalculationUsageIndexImpl(
        blockHead,
        available_size,
        alpha,
        beta,
        gamma,
        recomendet_size,
        extra_weigth
        );

      ++scanned_heads;
      const bool old_prune_flag = blockHead.value("prune_flag", false);
      const double old_index = blockHead.value("obsolescence_index", 0.0);
      if (old_prune_flag == pruno_flag &&
          std::abs(old_index - base_weight) < kMinimumIndexChange) {
        continue;
      }
      candidates.emplace_back(
          key,
          blockHead.value("head_block_id", std::string{}));
    }
    if (!candidates.empty()) {
      std::lock_guard lock(mutation_mutex_);
      rocksdb::WriteBatch batch;
      for (const auto& [key, head_block_id] : candidates) {
        const auto current = repository_->GetJson(key);
        if (!current.has_value() ||
            current->value("head_block_id", std::string{}) !=
                head_block_id) {
          continue;
        }
        const auto [base_weight, prune_flag] = RecalculationUsageIndexImpl(
            *current,
            available_size,
            alpha,
            beta,
            gamma,
            recomendet_size,
            extra_weigth);
        if (current->value("prune_flag", false) == prune_flag &&
            std::abs(current->value("obsolescence_index", 0.0) - base_weight) <
                kMinimumIndexChange) {
          continue;
        }
        auto updated = *current;
        updated["obsolescence_index"] = base_weight;
        updated["prune_flag"] = prune_flag;
        batch.Put(key, updated.dump());
        ++updated_heads;
      }
      if (batch.Count() > 0) {
        repository_->Write(batch, "update derived knowledge usage indexes");
      }
    }
    start_after = heads.back().first;
  }

  return nlohmann::json{
    {"status", "ok"},
    {"scanned_heads", scanned_heads},
    {"updated_heads", updated_heads},
    {"lineage_events_written", 0},
    {"available_size", available_size},
    {"recommended_size_reserve", recomendet_size},
  };
}

nlohmann::json KnowledgeStore::CleanUnusageData(const nlohmann::json &payload) {
  // Older controllers send an empty request on a timer.
  if (!payload.is_object() || !payload.value("apply", false)) {
    return nlohmann::json{{"status", "skipped"}, {"reason", "explicit_apply_required"},
                          {"deleted_blocks", 0}};
  }
  long long required_to_clean = 10 * std::pow(1024, 3);
  if (auto json = repository_->GetJson("storage_options")) {
    required_to_clean = json->value("recommended_size_reserve", required_to_clean);
  }
  required_to_clean = std::max(required_to_clean,
                               1ll * 1024 * 1024 * 1024); // default 1GB if not setted
  required_to_clean = payload.value("required_size", required_to_clean);   // deafult recommended size if not setted
  const long long available_size = GetAvailableSpace();

  if (required_to_clean <= available_size) {
    return nlohmann::json{
                          {"status", "clean is not required"},
                          };
  }

  required_to_clean -= available_size;

  constexpr std::size_t kPageSize = 512;
  const auto limit = std::clamp<std::size_t>(
      payload.value("limit", std::size_t{100}), 1, 1000);
  const auto scan_limit = std::clamp<std::size_t>(
      payload.value("scan_limit", std::size_t{4096}), 1, 10000);
  std::string start_after = payload.value("start_after", std::string{});
  std::size_t scanned_heads = 0;
  std::size_t deleted_blocks = 0;
  unsigned long long estimated_bytes = 0;
  bool reached_end = false;
  while (required_to_clean > 0 && deleted_blocks < limit &&
         scanned_heads < scan_limit) {
    const auto page_size = std::min(kPageSize, scan_limit - scanned_heads);
    const auto heads = repository_->ScanJsonPage("heads:", start_after, page_size);
    if (heads.empty()) {
      reached_end = true;
      break;
    }
    std::size_t page_scanned = 0;
    for (const auto& [key, blockHead] : heads) {
      ++scanned_heads;
      ++page_scanned;
      start_after = key;
      if (!blockHead.value("prune_flag", false)) {
        continue;
      }
      const double obsolescence_index = blockHead.value("obsolescence_index", 0.0);
      if (obsolescence_index < 1.0) {
        throw std::runtime_error("obsolescence_index is less then 1.0. Please report to a bug");
      }

      auto payload_with_delete_reason = payload;
      payload_with_delete_reason["deleted_by"] = "clean data system";
      payload_with_delete_reason["reason"] =
          "this data was marked to clean with obsolescence_index: " +
          std::to_string(obsolescence_index);
      const auto delete_result = DeleteBlock(
          blockHead.value("head_block_id", std::string{}),
          payload_with_delete_reason);
      if (delete_result.value("status", std::string{}) != "deleted") {
        continue;
      }

      const auto block_size = blockHead.value("size", 0ull);
      estimated_bytes += block_size;
      required_to_clean -= static_cast<long long>(
          std::min<unsigned long long>(
              block_size,
              static_cast<unsigned long long>(required_to_clean)));
      ++deleted_blocks;
      if (required_to_clean <= 0 || deleted_blocks >= limit) {
        break;
      }
    }
    if (page_scanned == heads.size() && heads.size() < page_size) {
      reached_end = true;
      break;
    }
  }

  return nlohmann::json{
    {"status", deleted_blocks > 0 ? "cleaned" : "clean is required, but skipped"},
    {"scanned_heads", scanned_heads},
    {"deleted_blocks", deleted_blocks},
    {"estimated_bytes", estimated_bytes},
    {"remaining_required_bytes", std::max(0ll, required_to_clean)},
    {"limit", limit},
    {"scan_limit", scan_limit},
    {"next_cursor", start_after},
    {"complete", required_to_clean <= 0 || reached_end},
  };

}

nlohmann::json KnowledgeStore::SetRecomendetStorageSize(const nlohmann::json &payload) {
  if (payload.empty()) {
    throw std::runtime_error("body request is required");
  }

  if (!payload.is_object()) {
    throw std::runtime_error("The request body must be a JSON object");
  }

  if (!payload.contains("recommended_size_reserve")) {
    throw std::runtime_error("The request body must contain 'recommended_size_reserve'");
  }

  auto size_value = payload["recommended_size_reserve"];
  if (!size_value.is_number_integer() && !size_value.is_number_unsigned()) {
    throw std::runtime_error("The 'recommended_size_reserve' must be an unsigned integer");
  }

  unsigned long long sizeInBytes = size_value.get<unsigned long long>();
  SetRecomendetStorageSize(sizeInBytes);

  return nlohmann::json{
    {"status", "successful"}
  };
}

nlohmann::json KnowledgeStore::SetRecomendetStorageSize(const unsigned long long sizeInBytes) {
  nlohmann::json result;
  if (repository_) {
    result = nlohmann::json{
                            {"recommended_size_reserve", sizeInBytes},
                            };

    repository_->PutJson("storage_options", result);
  }

  return result;
}

nlohmann::json KnowledgeStore::SetExtraWeightByType(const nlohmann::json &payload) {
  if (payload.empty()) {
    throw std::runtime_error("body request is required");
  }

  auto data = payload.value("data", nlohmann::json::array());
  if (data.empty()) {
    throw std::runtime_error("The request body must contain an array containing the block types and their weights.");
  }

  if (!data.is_array()) {
    throw std::runtime_error("The data is not array");
  }

  for (const auto& pair : data) {
    if (pair.is_object()) {
      int type = pair.value("type", -1);
      if (type < 0) {
        continue;
      }
      double weight = pair.value("weight", 0);

      // the weight value must be in 0 - 1 range
      weight = std::clamp(weight, 0.0, 1.0);

      auto new_weight = nlohmann::json{
        {"type", type},
        {"weight", weight}

      };

      repository_->PutJson("weights_of_block_types:" + std::to_string(type), new_weight);


    } else {
      throw std::runtime_error("The data array has bud pairs");

    }
  }

  return nlohmann::json{
    {"status", "successful"}
  };

}

double KnowledgeStore::getExtraWeightByType(const std::string& type) const {

  for (const auto& [key, value] : repository_->ScanJson("weights_of_block_types") ) {
    if (key == type) {
      return value.value("weight", 0.0);
    }
  }

  return 0.0;
}

std::string KnowledgeStore::UtcNow() const {
  const auto now = std::chrono::system_clock::now();
  const std::time_t time = std::chrono::system_clock::to_time_t(now);
  std::tm tm{};
#if defined(_WIN32)
  gmtime_s(&tm, &time);
#else
  gmtime_r(&time, &tm);
#endif
  std::ostringstream stream;
  stream << std::put_time(&tm, "%Y-%m-%dT%H:%M:%SZ");
  return stream.str();
}

std::string KnowledgeStore::NewId(const std::string& prefix) const {
  static std::mt19937_64 rng(std::random_device{}());
  const auto now = std::chrono::system_clock::now().time_since_epoch().count();
  std::ostringstream stream;
  stream << prefix << "_" << std::hex << now << rng();
  return stream.str();
}

naim::knowledge::KnowledgeSequence KnowledgeStore::LatestEventSequence(
    rocksdb::WriteBatchWithIndex* pending) const {
  const auto value = repository_->GetRaw("meta:latest_event_sequence", pending);
  if (!value.has_value()) {
    return 0;
  }
  return value->empty() ? 0 : std::stoll(*value);
}

std::string KnowledgeStore::RetrievalTermPrefix(
  const std::string& plane_id,
  const std::string& term) {
  return "p:" + naim::ComputeSha256Hex(plane_id) +
         ":t:" + naim::ComputeSha256Hex(term) + ":";
}

std::string KnowledgeStore::ScopedRetrievalTermPrefix(
  const std::string& plane_id, const std::string& scope_id, const std::string& term) {
  return "s:" + naim::ComputeSha256Hex(plane_id) + ":" +
         naim::ComputeSha256Hex(scope_id) + ":t:" + naim::ComputeSha256Hex(term) + ":";
}

void KnowledgeStore::IndexInteractionBlock(
  rocksdb::WriteBatchBase& batch,
  const nlohmann::json& block) const {
  const std::string block_id = block.value("block_id", std::string{});
  const std::string plane_id = block.value("owner_plane_id", std::string{});
  const auto payload = block.value("payload", nlohmann::json::object());
  const bool retrievable = block.value(
    "interaction_retrievable",
    payload.is_object() ? payload.value("interaction_retrievable", true) : true);
  if (block_id.empty() || plane_id.empty() || !retrievable) {
    return;
  }
  const std::string reference =
    nlohmann::json{{"block_id", block_id}}.dump();
  auto scopes = JsonStringArray(block.value("scope_ids", nlohmann::json::array()));
  // Private data of one owner is found only through its scope, so that it
  // does not take the candidate limit of the plane index.
  const bool owner_private =
      !scopes.empty() && std::all_of(scopes.begin(), scopes.end(), [](const std::string& scope) {
        return naim::knowledge::IsProtectedKnowledgeScope(scope);
      });
  if (scopes.empty()) scopes.emplace_back();
  for (const auto& term : KnowledgeTextProcessor::TermsForBlock(block)) {
    if (!owner_private) {
      repository_->PutRetrieval(batch, RetrievalTermPrefix(plane_id, term) + block_id, reference);
    }
    for (const auto& scope : scopes)
      repository_->PutRetrieval(batch, ScopedRetrievalTermPrefix(plane_id, scope, term) + block_id,
                                reference);
  }
}

void KnowledgeStore::RemoveInteractionBlockIndex(
  rocksdb::WriteBatchBase& batch,
  const nlohmann::json& block) const {
  const std::string block_id = block.value("block_id", std::string{});
  const std::string plane_id = block.value("owner_plane_id", std::string{});
  if (block_id.empty() || plane_id.empty()) {
    return;
  }
  for (const auto& term : KnowledgeTextProcessor::TermsForBlock(block)) {
    repository_->DeleteRetrieval(
      batch,
      RetrievalTermPrefix(plane_id, term) + block_id);
    auto scopes = JsonStringArray(block.value("scope_ids", nlohmann::json::array()));
    if (scopes.empty()) scopes.emplace_back();
    for (const auto& scope : scopes)
      repository_->DeleteRetrieval(batch, ScopedRetrievalTermPrefix(plane_id, scope, term) + block_id);
  }
}

void KnowledgeStore::EnsureLineageMetadata() {
  const auto latest = LatestEventSequence();
  naim::knowledge::KnowledgeSequence verified = 0;
  if (const auto stored = repository_->GetRaw("meta:lineage_verified_sequence");
      stored.has_value() && !stored->empty()) {
    verified = std::stoll(*stored);
  }
  if (verified < 0 || verified > latest) {
    throw std::runtime_error("knowledge lineage checkpoint is outside the event range");
  }
  std::string previous = EventChainHash(verified);
  if (verified > 0 && previous.empty()) verified = 0;
  if (verified == 0 && latest > 0) {
    const auto latest_event = repository_->GetRaw(KnowledgeStoreKeys::EventKey(latest));
    const auto latest_hash = EventChainHash(latest);
    if (latest_event.has_value() && !latest_hash.empty()) {
      verified = latest;
      previous = latest_hash;
    } else if (latest_event.has_value()) {
      const std::string baseline_hash = naim::ComputeSha256Hex(
        "knowledge-lineage-imported-head-v1\n" + std::to_string(latest) + "\n" +
        *latest_event);
      const nlohmann::json baseline{
        {"mode", "imported-head"},
        {"event_sequence", latest},
        {"event_hash", baseline_hash},
        {"hash_algorithm", "sha256"},
        {"verification_scope", "head-event-only"},
        {"imported_at", UtcNow()},
      };
      rocksdb::WriteBatch baseline_batch;
      baseline_batch.Put(
        "meta:event_chain_hash:" + std::to_string(latest), baseline_hash);
      baseline_batch.Put("meta:lineage_verified_sequence", std::to_string(latest));
      baseline_batch.Put("meta:lineage_baseline", baseline.dump());
      repository_->Write(baseline_batch, "import legacy knowledge lineage baseline");
      verified = latest;
      previous = baseline_hash;
    }
  }
  rocksdb::WriteBatch batch;
  for (auto sequence = verified + 1; sequence <= latest; ++sequence) {
    const auto key = "meta:event_chain_hash:" + std::to_string(sequence);
    if (const auto stored = repository_->GetRaw(key); stored.has_value()) {
      previous = *stored;
      continue;
    }
    const auto event = repository_->GetRaw(KnowledgeStoreKeys::EventKey(sequence));
    if (!event.has_value()) {
      throw std::runtime_error(
        "knowledge event chain is incomplete at sequence " + std::to_string(sequence));
    }
    previous = naim::ComputeSha256Hex(previous + "\n" + *event);
    batch.Put(key, previous);
    if (batch.Count() >= 1000) {
      repository_->Write(batch, "migrate knowledge event hash chain batch");
      batch.Clear();
    }
  }
  if (batch.Count() > 0) {
    repository_->Write(batch, "migrate knowledge event hash chain");
  }
  repository_->PutRaw("meta:lineage_verified_sequence", std::to_string(latest));
  if (!repository_->GetRaw("meta:lineage_id").has_value()) {
    const auto first = repository_->GetRaw(KnowledgeStoreKeys::EventKey(1));
    const std::string seed = first.has_value()
        ? *first
        : NewId("empty-vault-lineage");
    repository_->PutRaw("meta:lineage_id", "kvln_" + naim::ComputeSha256Hex(seed));
  }
}

std::string KnowledgeStore::EventChainHash(
  naim::knowledge::KnowledgeSequence sequence,
    rocksdb::WriteBatchWithIndex* pending) const {
  if (sequence <= 0) {
    return {};
  }
  return repository_->GetRaw(
    "meta:event_chain_hash:" + std::to_string(sequence), pending).value_or("");
}

naim::knowledge::KnowledgeSequence KnowledgeStore::LastCheckpointSequence(
  const std::string& plane_id,
  const std::string& capsule_id) const {
  const std::string replica_key = plane_id + ":" + capsule_id;
  const auto progress = repository_->GetJson("replica_progress:" + replica_key);
  auto latest = progress ? progress->get<naim::knowledge::KnowledgeSequence>() : 0;
  for (const auto& [key, checkpoint] :
       repository_->ScanJson("replica_checkpoints:" + replica_key + ":")) {
    if (checkpoint.value("status", std::string{}) != "completed") {
      continue;
    }
    latest = std::max(
      latest, checkpoint.value("overlay_event_seq_to", naim::knowledge::KnowledgeSequence{0}));
  }
  return latest;
}

naim::knowledge::KnowledgeSequence KnowledgeStore::AppendEvent(
  const std::string& type,
  const std::vector<std::string>& knowledge_ids,
  const std::vector<std::string>& block_ids,
  const nlohmann::json& payload,
  rocksdb::WriteBatchWithIndex* pending) {
  std::lock_guard lock(mutation_mutex_);
  const auto sequence = LatestEventSequence(pending) + 1;
  std::string previous_hash = EventChainHash(sequence - 1, pending);
  rocksdb::WriteBatch local_batch;
  rocksdb::WriteBatchBase& batch = pending
      ? static_cast<rocksdb::WriteBatchBase&>(*pending) : local_batch;
  AppendEventToBatch(
    batch,
    sequence,
    previous_hash,
    type,
    knowledge_ids,
    block_ids,
    payload);
  if (!pending) {
    repository_->Write(local_batch, "append knowledge event");
  }
  return sequence;
}

naim::knowledge::KnowledgeSequence KnowledgeStore::AppendEventToBatch(
  rocksdb::WriteBatchBase& batch,
  naim::knowledge::KnowledgeSequence sequence,
  std::string& previous_hash,
  const std::string& type,
  const std::vector<std::string>& knowledge_ids,
  const std::vector<std::string>& block_ids,
  const nlohmann::json& payload,
  bool update_latest_sequence) {
  nlohmann::json event{
                       {"sequence", sequence},
                       {"event_id", NewId("evt")},
                       {"type", type},
                       {"scope_ids", nlohmann::json::array()},
                       {"knowledge_ids", knowledge_ids},
                       {"block_ids", block_ids},
                       {"payload", payload},
                       {"created_at", UtcNow()},
                       {"created_by", "naim-knowledged"},
                       };
  const auto serialized_event = event.dump();
  batch.Put(KnowledgeStoreKeys::EventKey(sequence), serialized_event);
  if (update_latest_sequence) {
    batch.Put("meta:latest_event_sequence", std::to_string(sequence));
    batch.Put("meta:lineage_verified_sequence", std::to_string(sequence));
  }
  previous_hash = naim::ComputeSha256Hex(previous_hash + "\n" + serialized_event);
  batch.Put(
    "meta:event_chain_hash:" + std::to_string(sequence),
    previous_hash);
  return sequence;
}

void KnowledgeStore::PersistReviewItem(const naim::knowledge::ReviewItem& item,
    rocksdb::WriteBatchWithIndex* pending) {
  auto item_json = naim::knowledge::KnowledgeJsonCodec::ToJson(item);
  if (!item_json.contains("status")) {
    item_json["status"] = item.status.empty() ? "pending" : item.status;
  }
  const auto key = "review_items:" + item.review_id;
  if (pending) {
    pending->Put(key, item_json.dump());
  } else {
    repository_->PutJson(key, item_json);
  }
  AppendEvent(
    "review.queued",
    {item.knowledge_id},
    {},
    nlohmann::json{{"review_id", item.review_id}, {"overlay_change_id", item.overlay_change_id}},
    pending);
}

bool KnowledgeStore::ScopeAllowed(
  const nlohmann::json& record_scope_ids,
  const std::vector<std::string>& requested_scope_ids,
  const std::string& owner_scope) const {
  return naim::knowledge::KnowledgeScopeAllowed(record_scope_ids, requested_scope_ids, owner_scope);
}

std::string KnowledgeStore::RequestOwnerScope(const nlohmann::json& payload) {
  const auto value = payload.value("owner_scope", nlohmann::json());
  return value.is_string() && value.get_ref<const std::string&>().starts_with("owner:")
             ? value.get<std::string>()
             : std::string{};
}

std::vector<std::string> KnowledgeStore::JsonStringArray(const nlohmann::json& value) {
  std::vector<std::string> result;
  if (!value.is_array()) {
    return result;
  }
  for (const auto& item : value) {
    if (item.is_string()) {
      result.push_back(item.get<std::string>());
    }
  }
  return result;
}

std::string KnowledgeStore::JsonText(const nlohmann::json& value) {
  return value.dump();
}

std::string KnowledgeStore::NormalizeTerm(const std::string& value) {
  std::string result;
  bool previous_space = false;
  for (unsigned char ch : value) {
    if (std::isalnum(ch)) {
      result.push_back(static_cast<char>(std::tolower(ch)));
      previous_space = false;
    } else if (!previous_space && !result.empty()) {
      result.push_back(' ');
      previous_space = true;
    }
  }
  while (!result.empty() && result.back() == ' ') {
    result.pop_back();
  }
  return result;
}

std::string KnowledgeStore::MarkdownEscape(const std::string& value) {
  std::string result;
  result.reserve(value.size());
  for (char ch : value) {
    if (ch == '\r') {
      continue;
    }
    result.push_back(ch);
  }
  return result;
}

}  // namespace naim::knowledge_runtime

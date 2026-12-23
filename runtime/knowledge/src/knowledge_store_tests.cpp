#include "naim/knowledge/context_budget.h"
#include "naim/runtime/knowledge/knowledge_index_links.h"
#include "naim/runtime/knowledge/knowledge_store.h"
#include "naim/runtime/knowledge/knowledge_store_keys.h"
#include "naim/runtime/knowledge/knowledge_text_processor.h"
#include "naim/runtime/knowledge/rocksdb_json_repository.h"
#include "naim/security/crypto_utils.h"

#include <rocksdb/perf_context.h>
#include <rocksdb/perf_level.h>
#include <rocksdb/write_batch.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <set>
#include <stdexcept>
#include <thread>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class TempStoreDirectory final {
 public:
  TempStoreDirectory() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    root_ = std::filesystem::temp_directory_path() /
            ("naim-knowledge-store-test-" + std::to_string(stamp));
    std::filesystem::create_directories(root_);
  }

  ~TempStoreDirectory() {
    std::error_code error;
    std::filesystem::remove_all(root_, error);
  }

  TempStoreDirectory(const TempStoreDirectory&) = delete;
  TempStoreDirectory& operator=(const TempStoreDirectory&) = delete;
  TempStoreDirectory(TempStoreDirectory&&) = delete;
  TempStoreDirectory& operator=(TempStoreDirectory&&) = delete;

  [[nodiscard]] std::filesystem::path StorePath() const { return root_ / "store"; }

 private:
  std::filesystem::path root_;
};

void MainStoreTest() {
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  naim::knowledge_runtime::KnowledgeStore store(store_path);
  store.Open();
  Expect(
    store.Status("kv-test").value("storage_engine", std::string{}) == "rocksdb",
    "canonical store should report rocksdb storage");
  const auto storage_metrics =
    store.Status("kv-test").value("storage_metrics", nlohmann::json::object());
  Expect(
    storage_metrics.value("configured_wal_limit_bytes", 0ULL) ==
      128ULL * 1024ULL * 1024ULL,
    "knowledge status should expose the bounded WAL profile");
  Expect(
    storage_metrics.value("configured_block_cache_bytes", 0ULL) ==
      64ULL * 1024ULL * 1024ULL,
    "knowledge status should expose the bounded block-cache profile");
  Expect(
    storage_metrics.contains("total_sst_bytes") &&
      storage_metrics.contains("block_cache_usage_bytes"),
    "knowledge status should expose RocksDB storage and memory metrics");

  const auto log_ingest = store.WriteLogSegments(nlohmann::json{
    {"scope_ids", nlohmann::json::array({"sentinel"})},
    {"segments", nlohmann::json::array({nlohmann::json{
      {"id", "seg-test-1"},
      {"watcher_id", "watcher-test"},
      {"source", "journald"},
      {"content_hash", "segment-test-hash"},
      {"events", nlohmann::json::array({nlohmann::json{{"body", "test event"}}})},
    }})},
  });
  Expect(log_ingest.value("status", std::string{}) == "accepted", "log segment ingest should accept a valid batch");
  Expect(log_ingest.value("accepted", nlohmann::json::array()).size() == 1, "log segment ingest should report accepted segment");
  Expect(
    store.ReadBlock("sentinel.log-segment.seg-test-1").contains("block"),
    "log segment ingest should persist a searchable Knowledge Vault block");
  Expect(
    store.ReadBlock("sentinel.log-segment.seg-test-1")
        .value("block", nlohmann::json::object())
        .value("text_index_mode", std::string{}) == "none",
    "log segment ingest should not add exact evidence to the term index");
  const auto first_status = store.Status("kv-test");
  Expect(!first_status.value("lineage_id", std::string{}).empty(),
         "knowledge store should expose persistent lineage identity");
  Expect(!first_status.value("head_event_hash", std::string{}).empty(),
         "knowledge store should expose a committed event-chain hash");
  const auto first_sequence = first_status.value("latest_event_sequence", 0);
  store.WriteLogSegments(nlohmann::json{
    {"scope_ids", nlohmann::json::array({"sentinel"})},
    {"segments", nlohmann::json::array({nlohmann::json{
      {"id", "seg-test-1"},
      {"watcher_id", "watcher-test"},
      {"source", "journald"},
      {"content_hash", "segment-test-hash"},
      {"events", nlohmann::json::array({nlohmann::json{{"body", "test event"}}})},
    }})},
  });
  Expect(store.Status("kv-test").value("latest_event_sequence", 0) == first_sequence,
         "replayed deterministic Sentinel segment should be idempotent");
  Expect(store.Status("kv-test", first_sequence).value("checkpoint_event_hash", "") ==
             first_status.value("head_event_hash", ""),
         "checkpoint hash should identify the same committed history prefix");

  nlohmann::json batch_segments = nlohmann::json::array();
  for (int index = 0; index < 3; ++index) {
    batch_segments.push_back(nlohmann::json{
      {"id", "seg-batch-" + std::to_string(index)},
      {"watcher_id", "watcher-test"},
      {"source", "journald"},
      {"content_hash", "segment-batch-hash-" + std::to_string(index)},
      {"events", nlohmann::json::array({nlohmann::json{{"body", "batch event"}}})},
    });
  }
  const auto before_batch_sequence =
    store.Status("kv-test").value("latest_event_sequence", 0);
  const auto batch_ingest = store.WriteLogSegments(nlohmann::json{
    {"scope_ids", nlohmann::json::array({"sentinel"})},
    {"segments", batch_segments},
  });
  const auto after_batch_status = store.Status("kv-test");
  Expect(batch_ingest.value("accepted", nlohmann::json::array()).size() == 3,
         "log segment batch should report every accepted segment");
  Expect(after_batch_status.value("latest_event_sequence", 0) == before_batch_sequence + 6,
         "log segment batch should append a block and head event per segment");
  Expect(!after_batch_status.value("head_event_hash", std::string{}).empty(),
         "log segment batch should atomically extend the event hash chain");
  for (int index = 0; index < 3; ++index) {
    Expect(store.ReadBlock("sentinel.log-segment.seg-batch-" + std::to_string(index))
             .contains("block"),
           "log segment batch should persist every block");
  }
  store.WriteLogSegments(nlohmann::json{
    {"scope_ids", nlohmann::json::array({"sentinel"})},
    {"segments", batch_segments},
  });
  Expect(store.Status("kv-test").value("latest_event_sequence", 0) ==
           after_batch_status.value("latest_event_sequence", 0),
         "replayed log segment batch should be idempotent");

  const auto concurrent_payload = [](const std::string& prefix) {
    nlohmann::json segments = nlohmann::json::array();
    for (int index = 0; index < 2; ++index) {
      segments.push_back(nlohmann::json{
        {"id", prefix + "-" + std::to_string(index)},
        {"watcher_id", "watcher-test"},
        {"source", "journald"},
        {"content_hash", prefix + "-hash-" + std::to_string(index)},
        {"events", nlohmann::json::array({nlohmann::json{{"body", "concurrent event"}}})},
      });
    }
    return nlohmann::json{
      {"scope_ids", nlohmann::json::array({"sentinel"})},
      {"segments", std::move(segments)},
    };
  };
  const auto before_concurrent_sequence =
    store.Status("kv-test").value("latest_event_sequence", 0);
  auto concurrent_first = std::async(
    std::launch::async,
    [&] { return store.WriteLogSegments(concurrent_payload("seg-concurrent-a")); });
  auto concurrent_second = std::async(
    std::launch::async,
    [&] { return store.WriteLogSegments(concurrent_payload("seg-concurrent-b")); });
  Expect(concurrent_first.get().value("accepted", nlohmann::json::array()).size() == 2 &&
           concurrent_second.get().value("accepted", nlohmann::json::array()).size() == 2,
         "concurrent log segment requests should both commit");
  Expect(store.Status("kv-test").value("latest_event_sequence", 0) ==
           before_concurrent_sequence + 8,
         "concurrent preparation should preserve serialized event-chain sequence allocation");

  auto duplicate_segments = nlohmann::json::array({batch_segments.front(), batch_segments.front()});
  try {
    store.WriteLogSegments(nlohmann::json{
      {"scope_ids", nlohmann::json::array({"sentinel"})},
      {"segments", duplicate_segments},
    });
    Expect(false, "duplicate ids in one log segment request should be rejected");
  } catch (const std::exception& error) {
    Expect(std::string(error.what()).find("duplicate ids") != std::string::npos,
           "duplicate log segment ids should return a specific validation error");
  }

  const auto ingest = store.IngestSource(nlohmann::json{
                                                        {"source_kind", "document"},
                                                        {"source_ref", "doc://store-test"},
                                                        {"content", "Knowledge store scheduled merge and Markdown export test."},
                                                        {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                        {"metadata", nlohmann::json{{"title", "Store Test"}}},
                                                        });
  Expect(ingest.value("status", std::string{}) == "accepted", "source ingest should accept");
  Expect(!ingest.value("chunks", nlohmann::json::array()).empty(), "source ingest should chunk content");
  Expect(!ingest.value("claims", nlohmann::json::array()).empty(), "source ingest should extract claims");
  const auto stored_source = store.ReadBlock(ingest.value("source_block_id", std::string{}));
  const auto stored_source_payload =
      stored_source.value("block", nlohmann::json::object())
          .value("payload", nlohmann::json::object());
  Expect(!stored_source_payload.contains("chunks") &&
             !stored_source_payload.contains("claims") &&
             !stored_source_payload.contains("relation_candidates") &&
             stored_source_payload.value("chunk_count", 0) > 0 &&
             stored_source_payload.value("claim_count", 0) > 0,
         "source blocks should keep extraction counts without duplicate extracted content");

  const auto duplicate = store.IngestSource(nlohmann::json{
                                                           {"source_kind", "document"},
                                                           {"source_ref", "doc://store-test"},
                                                           {"content", "Knowledge store scheduled merge and Markdown export test."},
                                                           {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                           });
  Expect(duplicate.value("status", std::string{}) == "duplicate", "source ingest should deduplicate");

  const auto restricted = store.IngestSource(nlohmann::json{
                                                            {"source_kind", "document"},
                                                            {"source_ref", "doc://restricted-store-test"},
                                                            {"content", "restricted.example.internal should never leak into public export warnings."},
                                                            {"scope_ids", nlohmann::json::array({"scope.private"})},
                                                            {"metadata", nlohmann::json{{"title", "Restricted Store Test"}}},
                                                            });
  Expect(restricted.value("status", std::string{}) == "accepted", "restricted source ingest should accept");

  const auto search = store.Search(nlohmann::json{
                                                  {"query", "scheduled merge"},
                                                  {"scope_id", "scope.default"},
                                                  });
  Expect(!search.value("results", nlohmann::json::array()).empty(), "search should return result");

  const auto auto_head_write = store.WriteBlock(nlohmann::json{
                                                               {"block_id", "auto-head-block-v1"},
                                                               {"knowledge_id", "knowledge.auto-head"},
                                                               {"version_id", "v1"},
                                                               {"title", "Auto Head V1"},
                                                               {"body", "The first version should become the knowledge head."},
                                                               {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                               });
  Expect(
    auto_head_write.value("event_sequence", 0) ==
      auto_head_write.value("head_event_sequence", 0),
    "write block should report the head update as latest event sequence");
  const auto auto_head_v1 = store.ResolveHead("knowledge.auto-head").value("head", nlohmann::json(nullptr));
  Expect(auto_head_v1.is_object(), "write block should create a knowledge head");
  Expect(
    auto_head_v1.value("head_block_id", std::string{}) == "auto-head-block-v1",
    "write block should point head to the written block");

  store.WriteBlock(nlohmann::json{
                                  {"block_id", "auto-head-block-v2"},
                                  {"knowledge_id", "knowledge.auto-head"},
                                  {"version_id", "v2"},
                                  {"title", "Auto Head V2"},
                                  {"body", "The second version should replace the knowledge head."},
                                  {"scope_ids", nlohmann::json::array({"scope.default"})},
                                  });
  const auto auto_head_v2 = store.ResolveHead("knowledge.auto-head").value("head", nlohmann::json(nullptr));
  Expect(
    auto_head_v2.value("head_block_id", std::string{}) == "auto-head-block-v2",
    "write block should advance head for the same knowledge id");
  Expect(
    auto_head_v2.value("version_id", std::string{}) == "v2",
    "advanced head should expose the latest version id");

  store.WriteBlock(nlohmann::json{
                                  {"block_id", "lt-cypher-ai.market.assets"},
                                  {"knowledge_id", "lt-cypher-ai.market.assets"},
                                  {"title", "lt-cypher-ai market asset memory"},
                                  {"body", "BTC latest price and bitcoin market observations from DemoExchange and CoinGecko."},
                                  {"scope_ids", nlohmann::json::array({"scope.default"})},
                                  });
  const auto token_search = store.Search(nlohmann::json{
                                                        {"query", "bitcoin market BTC DemoExchange"},
                                                        {"scope_id", "scope.default"},
                                                        {"limit", 5},
                                                        });
  const auto token_results = token_search.value("results", nlohmann::json::array());
  Expect(!token_results.empty(), "token search should find deterministic market blocks");
  Expect(
    token_results.front().value("block_id", std::string{}) ==
      "lt-cypher-ai.market.assets",
    "token search should rank the matching deterministic market block first");

  store.WriteBlock(nlohmann::json{
                                  {"block_id", "unicode-search-block"},
                                  {"knowledge_id", "knowledge.unicode-search"},
                                  {"title", "Температура кластера"},
                                  {"body", "Обнаружен перегрев вычислительного узла."},
                                  {"scope_ids", nlohmann::json::array({"scope.default"})},
                                  });
  const auto unicode_search = store.Search(nlohmann::json{
                                                          {"query", "перегрев узла"},
                                                          {"scope_id", "scope.default"},
                                                          });
  Expect(
    unicode_search.dump().find("unicode-search-block") != std::string::npos,
    "UTF-8 terms should be searchable through the inverted index");

  store.WriteBlock(nlohmann::json{
      {"block_id", "exact-only-observation"},
      {"knowledge_id", "knowledge.exact-only-observation"},
      {"title", "Sentinel exact observation"},
      {"body", "Telemetry content must not expand the inverted term index."},
      {"text_index_mode", "none"},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
  });
  const auto exact_only_term_search = store.Search(nlohmann::json{
      {"query", "Telemetry content expand"},
      {"scope_id", "scope.default"},
  });
  Expect(
    exact_only_term_search.dump().find("exact-only-observation") == std::string::npos,
    "blocks with text indexing disabled should not enter the inverted term index");
  const auto exact_only_selected_search = store.Search(nlohmann::json{
      {"query", ""},
      {"scope_id", "scope.default"},
      {"selected_knowledge_ids",
       nlohmann::json::array({"knowledge.exact-only-observation"})},
  });
  Expect(
    exact_only_selected_search.dump().find("exact-only-observation") != std::string::npos,
    "blocks with text indexing disabled should remain available by knowledge id");

  store.WriteBlock(nlohmann::json{
      {"block_id", "mutable-term-block"},
      {"knowledge_id", "knowledge.mutable-term-block"},
      {"title", "Mutable term block"},
      {"body", "obsoleteuniqueterm"},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
  });
  store.WriteBlock(nlohmann::json{
      {"block_id", "mutable-term-block"},
      {"knowledge_id", "knowledge.mutable-term-block"},
      {"title", "Mutable term block"},
      {"body", "replacementuniqueterm"},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
  });
  const auto obsolete_term_search = store.Search(nlohmann::json{
      {"query", "obsoleteuniqueterm"},
      {"scope_id", "scope.default"},
  });
  Expect(
    obsolete_term_search.dump().find("mutable-term-block") == std::string::npos,
    "updating a block should remove stale term index entries");
  const auto replacement_term_search = store.Search(nlohmann::json{
      {"query", "replacementuniqueterm"},
      {"scope_id", "scope.default"},
  });
  Expect(
    replacement_term_search.dump().find("mutable-term-block") != std::string::npos,
    "updating a block should index its current terms");

  bool rejected_invalid_text_index_mode = false;
  try {
    store.WriteBlock(nlohmann::json{
        {"block_id", "invalid-index-mode"},
        {"knowledge_id", "knowledge.invalid-index-mode"},
        {"text_index_mode", "unexpected"},
        {"scope_ids", nlohmann::json::array({"scope.default"})},
    });
  } catch (const std::exception& error) {
    rejected_invalid_text_index_mode =
        std::string(error.what()).find("text_index_mode") != std::string::npos;
  }
  Expect(rejected_invalid_text_index_mode,
         "write block should reject an unsupported text index mode");

  const auto selected_search = store.Search(nlohmann::json{
                                                           {"query", ""},
                                                           {"scope_id", "scope.default"},
                                                           {"selected_knowledge_ids", nlohmann::json::array({"knowledge.auto-head"})},
                                                           });
  Expect(
    selected_search.dump().find("auto-head-block-v2") != std::string::npos,
    "selected knowledge should resolve directly through its current head");
  Expect(
    selected_search.dump().find("auto-head-block-v1") == std::string::npos,
    "selected knowledge should not scan and return superseded versions");

  for (int index = 0; index < 250; ++index) {
    store.WriteBlock(nlohmann::json{
                                    {"block_id", "noise-block-" + std::to_string(index)},
                                    {"knowledge_id", "knowledge.noise." + std::to_string(index)},
                                    {"title", "Noise block " + std::to_string(index)},
                                    {"body", "Large unrelated term index should not slow targeted delete."},
                                    {"scope_ids", nlohmann::json::array({"scope.noise"})},
                                    });
  }
  const auto missing_graph_started = std::chrono::steady_clock::now();
  const auto missing_graph = store.GraphNeighborhood(nlohmann::json{
    {"knowledge_ids", nlohmann::json::array({"knowledge.missing-graph-center"})},
  });
  const auto missing_graph_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - missing_graph_started).count();
  Expect(missing_graph.value("nodes", nlohmann::json::array()).empty() &&
             missing_graph_ms < 100,
         "a missing graph center should use direct head lookup without a global block scan");
  store.WriteBlock(nlohmann::json{
                                  {"block_id", "delete-target-block"},
                                  {"knowledge_id", "knowledge.delete-target"},
                                  {"title", "Delete Target"},
                                  {"body", "Targeted delete should remove this exact term index."},
                                  {"scope_ids", nlohmann::json::array({"scope.default"})},
                                  });
  store.WriteRelation(nlohmann::json{
                                     {"relation_id", "delete-target-out"},
                                     {"from_block_id", "delete-target-block"},
                                     {"to_block_id", "lt-cypher-ai.market.assets"},
                                     {"type", "related"},
                                     });
  store.WriteRelation(nlohmann::json{
                                     {"relation_id", "delete-target-in"},
                                     {"from_block_id", "lt-cypher-ai.market.assets"},
                                     {"to_block_id", "delete-target-block"},
                                     {"type", "related"},
                                     });
  const auto delete_started = std::chrono::steady_clock::now();
  const auto delete_result = store.DeleteBlock(
      "delete-target-block",
      nlohmann::json{{"reason", "test targeted delete"}});
  const auto delete_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - delete_started).count();
  Expect(
    delete_result.value("status", std::string{}) == "deleted",
    "delete block should return deleted status");
  Expect(delete_ms < 500, "delete block should avoid full-store index scans");
  Expect(
    store.ReadBlock("delete-target-block").value("status", std::string{}) == "deleted",
    "deleted block should be returned as a tombstone on raw reads");
  Expect(
    store.ResolveHead("knowledge.delete-target").value("head", nlohmann::json(nullptr)).is_null(),
    "delete block should remove the direct knowledge head");
  Expect(
    store.Neighbors("lt-cypher-ai.market.assets").value("neighbors", nlohmann::json::array()).empty(),
    "delete block should remove incoming and outgoing relation indexes");
  const auto after_delete_search = store.Search(nlohmann::json{
                                                               {"query", "Targeted delete exact"},
                                                               {"scope_id", "scope.default"},
                                                               });
  for (const auto& result : after_delete_search.value("results", nlohmann::json::array())) {
    Expect(
      result.value("block_id", std::string{}) != "delete-target-block",
      "deleted block should be absent from search results");
  }

  store.WriteBlock(nlohmann::json{
      {"block_id", "purge-target-a"},
      {"knowledge_id", "knowledge.purge-target-a"},
      {"title", "Synthetic retention target A"},
      {"body", "Synthetic payload must be physically removed."},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
  });
  store.WriteBlock(nlohmann::json{
      {"block_id", "purge-target-b"},
      {"knowledge_id", "knowledge.purge-target-b"},
      {"title", "Synthetic retention target B"},
      {"body", "Second synthetic payload must be physically removed."},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
  });
  store.WriteRelation(nlohmann::json{{"relation_id", "purge-target-relation"},
                                     {"from_block_id", "purge-target-a"},
                                     {"to_block_id", "purge-target-b"},
                                     {"type", "related"}});
  const auto purge = store.PurgeBlocks(
      nlohmann::json{{"block_ids", {"purge-target-a", "purge-target-b"}},
                     {"reason", "sentinel.synthetic.retention"},
                     {"purged_by", "sentinel-maintenance"}});
  Expect(purge.value("status", "") == "completed" && purge.at("purged").size() == 2,
         "batch purge should remove every requested block");
  Expect(store.ReadBlock("purge-target-a").value("error", "") == "not_found" &&
             store.ReadBlock("purge-target-b").value("error", "") == "not_found",
         "batch purge should physically remove block payloads");
  Expect(store.ResolveHead("knowledge.purge-target-a").at("head").is_null(),
         "batch purge should remove matching heads");
  Expect(store.Neighbors("purge-target-a").value("neighbors", nlohmann::json::array()).empty(),
         "batch purge should remove relation indexes");
  const auto repeated_purge = store.PurgeBlocks(
      nlohmann::json{{"block_ids", {"purge-target-a", "purge-target-b"}},
                     {"reason", "sentinel.synthetic.retention"}});
  Expect(repeated_purge.at("already_absent").size() == 2,
         "batch purge should be idempotent for already removed blocks");

  for (int index = 0; index < 3; ++index) {
    store.WriteBlock(nlohmann::json{
        {"block_id", "prefix-purge-target." + std::to_string(index)},
        {"knowledge_id", "knowledge.prefix-purge-target." + std::to_string(index)},
        {"title", "Prefix purge target"},
        {"body", "Bounded retention migration target."},
        {"scope_ids", nlohmann::json::array({"scope.default"})},
    });
  }
  store.WriteBlock(nlohmann::json{
      {"block_id", "prefix-purge-unrelated"},
      {"knowledge_id", "knowledge.prefix-purge-unrelated"},
      {"title", "Unrelated block"},
      {"body", "This block must remain."},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
  });
  const auto prefix_purge_first = store.PurgeBlocksByPrefix(nlohmann::json{
      {"block_id_prefix", "prefix-purge-target."},
      {"limit", 2},
      {"reason", "test retention migration"},
  });
  Expect(prefix_purge_first.value("processed", 0) == 2 &&
             !prefix_purge_first.value("complete", true),
         "prefix purge should process a bounded page");
  const auto prefix_purge_second = store.PurgeBlocksByPrefix(nlohmann::json{
      {"block_id_prefix", "prefix-purge-target."},
      {"start_after", prefix_purge_first.value("next_cursor", std::string{})},
      {"limit", 2},
      {"reason", "test retention migration"},
  });
  Expect(prefix_purge_second.value("processed", 0) == 1 &&
             prefix_purge_second.value("complete", false),
         "prefix purge should finish from the returned cursor");
  Expect(store.ReadBlock("prefix-purge-target.0").value("error", "") == "not_found" &&
             store.ReadBlock("prefix-purge-target.1").value("error", "") == "not_found" &&
             store.ReadBlock("prefix-purge-target.2").value("error", "") == "not_found",
         "prefix purge should remove only matching blocks across pages");
  Expect(store.ReadBlock("prefix-purge-unrelated").contains("block"),
         "prefix purge should retain blocks outside the requested prefix");

  store.WriteBlock(nlohmann::json{
      {"block_id", "prefix-age-target.old"},
      {"knowledge_id", "knowledge.prefix-age-target.old"},
      {"version_id", "2026-08-01T00:00:00.000Z"},
      {"title", "Expired prefix target"},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
  });
  store.WriteBlock(nlohmann::json{
      {"block_id", "prefix-age-target.current"},
      {"knowledge_id", "knowledge.prefix-age-target.current"},
      {"version_id", "2026-08-24T00:00:00.000Z"},
      {"title", "Current prefix target"},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
  });
  const auto age_filtered_purge = store.PurgeBlocksByPrefix(nlohmann::json{
      {"block_id_prefix", "prefix-age-target."},
      {"version_id_before", "2026-08-17T00:00:00.000Z"},
  });
  Expect(age_filtered_purge.value("processed", 0) == 2 &&
             age_filtered_purge.value("purged", 0) == 1,
         "prefix purge should apply the optional version cutoff inside a bounded page");
  Expect(store.ReadBlock("prefix-age-target.old").value("error", "") == "not_found" &&
             store.ReadBlock("prefix-age-target.current").contains("block"),
         "prefix purge should preserve blocks at or after the version cutoff");

  const auto first_list_page = store.Search(nlohmann::json{
      {"list_all", true},
      {"limit", 1},
  });
  const auto second_list_page = store.Search(nlohmann::json{
      {"list_all", true},
      {"limit", 1},
      {"start_after", first_list_page.value("next_cursor", std::string{})},
  });
  Expect(first_list_page.value("results", nlohmann::json::array()).size() == 1 &&
             !first_list_page.value("complete", true) &&
             second_list_page.value("results", nlohmann::json::array()).size() == 1 &&
             first_list_page.at("results").front().value("block_id", std::string{}) !=
                 second_list_page.at("results").front().value("block_id", std::string{}),
         "list-all search should advance through bounded pages");

  const auto client_export = store.ClientSyncExport(nlohmann::json{
                                                                   {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                                   });
  Expect(client_export.value("status", std::string{}) == "ok", "client sync export should succeed");
  Expect(!client_export.value("blocks", nlohmann::json::array()).empty(), "client sync export should include blocks");
  Expect(
    client_export.at("blocks").front().contains("_sync_hash"),
    "client sync export should include block sync hashes");
  const auto first_sync_page = store.ClientSyncExport(nlohmann::json{
      {"limit", 1},
      {"include_relations", false},
  });
  const auto second_sync_page = store.ClientSyncExport(nlohmann::json{
      {"limit", 1},
      {"include_relations", false},
      {"block_start_after", first_sync_page.value("block_next_cursor", std::string{})},
  });
  Expect(first_sync_page.value("blocks", nlohmann::json::array()).size() == 1 &&
             !first_sync_page.value("blocks_complete", true) &&
             !first_sync_page.value("block_next_cursor", std::string{}).empty() &&
             second_sync_page.value("blocks", nlohmann::json::array()).size() == 1 &&
             first_sync_page.at("blocks").front().value("block_id", std::string{}) !=
                 second_sync_page.at("blocks").front().value("block_id", std::string{}),
         "client sync export should advance through bounded pages");

  const auto client_push = store.ClientSyncPush(nlohmann::json{
                                                               {"writes",
                                                                nlohmann::json::array({nlohmann::json{
                                                                  {"outbox_id", "outbox-1"},
                                                                  {"entity_type", "kv_block"},
                                                                  {"entity_id", "maglev.client.block"},
                                                                  {"operation", "upsert"},
                                                                  {"base_hash", ""},
                                                                  {"payload",
                                                                   nlohmann::json{
                                                                                  {"block_id", "maglev.client.block"},
                                                                                  {"knowledge_id", "maglev.client.block"},
                                                                                  {"title", "Maglev Client Block"},
                                                                                  {"body", "Client-owned Knowledge Vault write."},
                                                                                  {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                                                  }},
                                                                  }})},
                                                               });
  Expect(
    client_push.at("accepted_outbox_ids") == nlohmann::json::array({"outbox-1"}),
    "client sync push should accept non-conflicting block writes");
  Expect(
    store.ReadBlock("maglev.client.block").value("block", nlohmann::json::object())
        .value("title", std::string{}) == "Maglev Client Block",
    "client sync push should persist accepted block");

  const auto conflicting_push = store.ClientSyncPush(nlohmann::json{
                                                                    {"writes",
                                                                     nlohmann::json::array({nlohmann::json{
                                                                       {"outbox_id", "outbox-2"},
                                                                       {"entity_type", "kv_block"},
                                                                       {"entity_id", "maglev.client.block"},
                                                                       {"operation", "upsert"},
                                                                       {"base_hash", "sha256:not-current"},
                                                                       {"payload",
                                                                        nlohmann::json{
                                                                                       {"block_id", "maglev.client.block"},
                                                                                       {"knowledge_id", "maglev.client.block"},
                                                                                       {"title", "Conflicting Maglev Client Block"},
                                                                                       {"body", "This should not overwrite remote state."},
                                                                                       {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                                                       }},
                                                                       }})},
                                                                    });
  Expect(
    !conflicting_push.value("conflicts", nlohmann::json::array()).empty(),
    "client sync push should report stale-base conflicts");
  Expect(
    store.ReadBlock("maglev.client.block").value("block", nlohmann::json::object())
        .value("title", std::string{}) == "Maglev Client Block",
    "client sync conflict should not overwrite remote block");

  store.WriteBlock(nlohmann::json{
    {"block_id", "maglev.client.delete"},
    {"knowledge_id", "maglev.client.delete"},
    {"title", "Maglev Client Delete"},
    {"body", "Client sync should delete this block."},
    {"scope_ids", nlohmann::json::array({"scope.default"})},
  });
  store.WriteRelation(nlohmann::json{
    {"relation_id", "maglev.client.delete.relation"},
    {"from_block_id", "maglev.client.block"},
    {"to_block_id", "maglev.client.delete"},
    {"type", "related"},
  });
  const auto relation_delete_push = store.ClientSyncPush(nlohmann::json{
    {"writes", nlohmann::json::array({nlohmann::json{
      {"outbox_id", "outbox-delete-relation"},
      {"entity_type", "kv_relation"},
      {"entity_id", "maglev.client.delete.relation"},
      {"operation", "delete"},
      {"payload", nlohmann::json{{"relation_id", "maglev.client.delete.relation"}, {"deleted", true}}},
    }})},
  });
  Expect(
    relation_delete_push.at("accepted_outbox_ids") ==
      nlohmann::json::array({"outbox-delete-relation"}),
    "client sync should accept relation deletion");
  const auto block_delete_push = store.ClientSyncPush(nlohmann::json{
    {"writes", nlohmann::json::array({nlohmann::json{
      {"outbox_id", "outbox-delete-block"},
      {"entity_type", "kv_block"},
      {"entity_id", "maglev.client.delete"},
      {"operation", "delete"},
      {"payload", nlohmann::json{{"block_id", "maglev.client.delete"}, {"deleted", true}}},
    }})},
  });
  Expect(
    block_delete_push.at("accepted_outbox_ids") == nlohmann::json::array({"outbox-delete-block"}) &&
      store.ReadBlock("maglev.client.delete").value("status", std::string{}) == "deleted",
    "client sync should persist block deletion as a tombstone");
  const auto repeated_block_delete_push = store.ClientSyncPush(nlohmann::json{
    {"writes", nlohmann::json::array({nlohmann::json{
      {"outbox_id", "outbox-delete-block-repeat"},
      {"entity_type", "kv_block"},
      {"entity_id", "maglev.client.delete"},
      {"operation", "delete"},
      {"payload", nlohmann::json{{"block_id", "maglev.client.delete"}, {"deleted", true}}},
    }})},
  });
  Expect(
    repeated_block_delete_push.at("accepted_outbox_ids") ==
      nlohmann::json::array({"outbox-delete-block-repeat"}),
    "client sync block deletion should be idempotent");

  const auto redacted = store.Search(nlohmann::json{
                                                    {"query", "scheduled merge"},
                                                    {"scope_id", "scope.other"},
                                                    });
  Expect(
    redacted.at("results").front().at("redaction").value("reason", std::string{}) ==
      "out_of_scope",
    "search should redact out-of-scope result");

  const std::string subject_scope = "external_subject:service-test:hash-test";
  store.WriteBlock(nlohmann::json{
      {"block_id", "subject-memory-private-test"},
      {"knowledge_id", "subject-memory-private-test"},
      {"plane_id", "plane-test"},
      {"title", "personal preference"},
      {"body", "cobalt otter private fact"},
      {"scope_ids", nlohmann::json::array({subject_scope})},
  });
  const auto subject_query = nlohmann::json{
      {"plane_id", "plane-test"}, {"query", "cobalt otter private fact"}};
  const auto unscoped_subject_result = store.Search(subject_query);
  Expect(unscoped_subject_result.at("results").empty(),
         "unscoped plane search must omit personal memory");
  const auto scoped_subject_result = store.Search(nlohmann::json{
      {"plane_id", "plane-test"}, {"query", "cobalt otter private fact"},
      {"scope_id", subject_scope}});
  Expect(!scoped_subject_result.at("results").empty() &&
             scoped_subject_result.at("results").front().value("summary", std::string{}) ==
                 "cobalt otter private fact",
         "owner search must read personal memory");
  const auto unscoped_context = store.Context(subject_query);
  Expect(unscoped_context.at("context").empty(),
         "unscoped model context must omit personal memory");
  const auto scoped_context = store.Context(nlohmann::json{
      {"plane_id", "plane-test"}, {"query", "cobalt otter private fact"},
      {"scope_id", subject_scope}});
  Expect(!scoped_context.at("context").empty(),
         "owner model context must include personal memory");

  const auto capsule = store.BuildCapsule(nlohmann::json{
                                                         {"plane_id", "plane-test"},
                                                         {"capsule_id", "cap-test"},
                                                         {"included", nlohmann::json::array({ingest.value("source_block_id", std::string{})})},
                                                         });
  Expect(capsule.value("capsule_id", std::string{}) == "cap-test", "capsule should build");
  Expect(
    store.ReadCapsule("cap-test").value("status", std::string{}) == "valid",
    "capsule should validate");
  Expect(
    capsule.at("manifest").value("storage_engine", std::string{}) == "rocksdb",
    "capsule manifest should advertise rocksdb-compatible storage");

  store.CatalogUpsert(nlohmann::json{
                                     {"object_id", ingest.value("source_block_id", std::string{})},
                                     {"shard_id", "storage-buildhost"},
                                     {"scope_ids", nlohmann::json::array({"scope.default"})},
                                     {"hints", nlohmann::json::array({"scheduled merge", "knowledge store"})},
                                     {"boundary_edges",
                                      nlohmann::json::array({nlohmann::json{
                                                                            {"edge_id", "edge-cross-shard"},
                                                                            {"from_object_id", ingest.value("source_block_id", std::string{})},
                                                                            {"to_object_id", "remote-block"},
                                                                            {"from_shard_id", "storage-buildhost"},
                                                                            {"to_shard_id", "storage-main"},
                                                                            {"type", "references"},
                                                                            {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                                            }})},
                                     {"shard_health", nlohmann::json{{"status", "healthy"}, {"detail", nlohmann::json::object()}}},
                                     });
  const auto route = store.QueryRoute(nlohmann::json{
                                                     {"query", "scheduled merge"},
                                                     {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                     });
  Expect(!route.value("shard_requests", nlohmann::json::array()).empty(), "query route should plan shard fetches");

  store.ScheduleReplicaMerge(nlohmann::json{
                                            {"plane_id", "plane-test"},
                                            {"capsule_id", "cap-test"},
                                            {"cadence", "daily"},
                                            });
  store.WriteOverlay(nlohmann::json{
                                    {"plane_id", "plane-test"},
                                    {"capsule_id", "cap-test"},
                                    {"change_type", "claim_add"},
                                    {"base_versions", nlohmann::json::object()},
                                    {"proposed_blocks",
                                     nlohmann::json::array({nlohmann::json{
                                       {"knowledge_id", "knowledge.store-test"},
                                       {"title", "Merged Store Claim"},
                                       {"body", "Merged through scheduled replica reconciliation."},
                                       {"scope_ids", nlohmann::json::array({"scope.default"})},
                                       }})},
                                    });
  const auto due = store.RunScheduledReplicaMerges(nlohmann::json{
                                                                  {"plane_id", "plane-test"},
                                                                  {"force", true},
                                                                  });
  Expect(due.at("jobs").front().value("status", std::string{}) == "completed", "scheduled merge should complete");
  const auto daily = store.ReconcileDailyReplicaSchedules(nlohmann::json{{"plane_id", "plane-test"}});
  Expect(daily.value("status", std::string{}) == "completed", "daily reconcile should complete");

  store.WriteOverlay(nlohmann::json{
                                    {"plane_id", "protected-plane"},
                                    {"capsule_id", "private-cap"},
                                    {"protected_plane", true},
                                    {"change_type", "claim_add"},
                                    {"base_versions", nlohmann::json::object()},
                                    {"proposed_blocks",
                                     nlohmann::json::array({nlohmann::json{
                                       {"knowledge_id", "knowledge.protected-leak-check"},
                                       {"title", "Protected Leak Check"},
                                       {"body", "Protected plane knowledge must not enter the common vault."},
                                       {"scope_ids", nlohmann::json::array({"scope.default"})},
                                       }})},
                                    });
  const auto protected_merge = store.TriggerReplicaMerge(nlohmann::json{
                                                                        {"plane_id", "protected-plane"},
                                                                        {"capsule_id", "private-cap"},
                                                                        });
  Expect(
    protected_merge.value("accepted", 0) == 0,
    "protected overlays should not merge into canonical knowledge");
  Expect(
    protected_merge.value("rejected", 0) == 1,
    "protected overlays should be counted as rejected by direct merge trigger");
  const auto protected_search = store.Search(nlohmann::json{
                                                            {"query", "Protected Leak Check"},
                                                            {"scope_id", "scope.default"},
                                                            });
  Expect(
    protected_search.dump().find("knowledge.protected-leak-check") == std::string::npos,
    "protected overlay content should not be searchable in the common vault");

  store.WriteOverlay(nlohmann::json{
                                    {"plane_id", "plane-test"},
                                    {"capsule_id", "cap-test"},
                                    {"change_type", "claim_add"},
                                    {"confidence", 0.1},
                                    {"proposed_blocks", nlohmann::json::array()},
                                    });
  store.TriggerReplicaMerge(nlohmann::json{{"plane_id", "plane-test"}, {"capsule_id", "cap-test"}});
  const auto reviews = store.ListReviewItems(nlohmann::json{{"status", "pending"}});
  Expect(!reviews.value("items", nlohmann::json::array()).empty(), "low confidence overlay should enter review");

  const auto context = store.Context(nlohmann::json{
                                                    {"query", "scheduled replica"},
                                                    {"scope_id", "scope.default"},
                                                    {"request_id", "req-store-test"},
                                                    {"token_budget", 1200},
                                                    {"plane_id", "plane-test"},
                                                    {"capsule_id", "cap-test"},
                                                    });
  Expect(!context.value("context", nlohmann::json::array()).empty(), "context should return bundle");

  const std::string source_block_id = ingest.value("source_block_id", std::string{});
  const auto linked = store.WriteBlock(nlohmann::json{
                                                      {"block_id", "delete-linked-block"},
                                                      {"knowledge_id", "knowledge.delete-linked"},
                                                      {"title", "Delete Linked Block"},
                                                      {"body", "A linked block used to verify relation cleanup."},
                                                      {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                      });
  (void)linked;
  const auto relation = store.WriteRelation(nlohmann::json{
                                                           {"relation_id", "rel-delete-test"},
                                                           {"from_block_id", source_block_id},
                                                           {"to_block_id", "delete-linked-block"},
                                                           {"type", "related"},
                                                           });
  Expect(relation.at("relation").value("relation_id", std::string{}) == "rel-delete-test", "relation should be written");
  bool rejected_duplicate_relation_id = false;
  try {
    store.WriteRelation(nlohmann::json{
      {"relation_id", "rel-delete-test"},
      {"from_block_id", "delete-linked-block"},
      {"to_block_id", source_block_id},
      {"type", "conflicts_with"},
    });
  } catch (const std::exception& error) {
    rejected_duplicate_relation_id =
      std::string(error.what()).find("relation_id already exists") != std::string::npos;
  }
  Expect(rejected_duplicate_relation_id,
         "relation writes should reject a duplicate primary identifier");
  Expect(
    !store.Neighbors(source_block_id).value("neighbors", nlohmann::json::array()).empty(),
    "relation should be visible before delete");
  const auto relation_delete = store.DeleteRelation("rel-delete-test", nlohmann::json{{"reason", "test relation cleanup"}});
  Expect(relation_delete.value("status", std::string{}) == "deleted", "relation delete should succeed");
  Expect(
    store.Neighbors(source_block_id).value("neighbors", nlohmann::json::array()).empty(),
    "relation should be hidden after delete");

  const auto source_delete = store.DeleteSource(source_block_id, nlohmann::json{{"reason", "test source cleanup"}});
  Expect(source_delete.value("status", std::string{}) == "deleted", "source delete should succeed by block id");
  const auto deleted_search = store.Search(nlohmann::json{
                                                          {"query", "scheduled merge"},
                                                          {"scope_id", "scope.default"},
                                                          });
  Expect(
    deleted_search.dump().find(source_block_id) == std::string::npos,
    "deleted source block should not be searchable");
  const auto deleted_graph = store.GraphNeighborhood(nlohmann::json{{"center_id", source_block_id}});
  Expect(
    deleted_graph.value("nodes", nlohmann::json::array()).empty(),
    "deleted source block should not appear in graph");
  const auto sequence_before_cleanup_plan =
      store.Status("knowledge-store-test").value("latest_event_sequence", 0ull);
  const auto cleanup_plan = store.Cleanup(nlohmann::json::object());
  Expect(cleanup_plan.at("status") == "planned", "empty cleanup must only preview changes");
  Expect(cleanup_plan.value("status", std::string{}) == "planned", "cleanup dry-run should plan");
  Expect(store.Status("knowledge-store-test").value("latest_event_sequence", 0ull) ==
             sequence_before_cleanup_plan,
         "cleanup dry-run should not append canonical events");
  const auto cleanup = store.Cleanup(nlohmann::json{{"apply", true}});
  Expect(cleanup.value("status", std::string{}) == "completed", "cleanup should complete");
  Expect(store.ReadBlock(source_block_id).contains("error"), "cleanup should physically purge deleted block");
  const auto sequence_before_repeated_cleanup =
      store.Status("knowledge-store-test").value("latest_event_sequence", 0ull);
  const auto repeated_cleanup = store.Cleanup(nlohmann::json{{"apply", true}});
  Expect(repeated_cleanup.value("purged_blocks", 1) == 0 &&
             repeated_cleanup.value("purged_sources", 1) == 0 &&
             repeated_cleanup.value("purged_relations", 1) == 0 &&
             repeated_cleanup.value("event_sequence", 0ull) ==
                 sequence_before_repeated_cleanup,
         "empty cleanup should not retain tombstones or append canonical events");

  const auto repair = store.RunRepair(nlohmann::json{{"apply", true}, {"full_rebuild", true}});
  Expect(repair.contains("report_id") &&
             repair.value("term_cleanup_strategy", std::string{}) == "range_tombstone" &&
             repair.value("term_range_cleared", false),
         "repair should clear the old term index with one range tombstone");
  const auto search_after_term_rebuild = store.Search(nlohmann::json{
    {"query", "second version replace knowledge head"},
    {"scope_id", "scope.default"},
  });
  Expect(!search_after_term_rebuild.value("results", nlohmann::json::array()).empty(),
         "full repair should restore the searchable term index after range deletion");
  const auto sequence_before_repair_plan =
      store.Status("knowledge-store-test").value("latest_event_sequence", 0ull);
  const auto bounded_repair_plan = store.RunRepair(nlohmann::json{
      {"apply", false},
      {"full_rebuild", true},
      {"max_findings", 1},
  });
  const auto sequence_after_repair_plan =
      store.Status("knowledge-store-test").value("latest_event_sequence", 0ull);
  Expect(bounded_repair_plan.value("finding_count", 0) > 1 &&
             bounded_repair_plan.value("findings_truncated", false) &&
             bounded_repair_plan.value("findings", nlohmann::json::array()).size() == 1 &&
             bounded_repair_plan.value("scanned_blocks", 0) > 1 &&
             bounded_repair_plan.value("event_sequence", 0ull) ==
                 sequence_before_repair_plan &&
             sequence_after_repair_plan == sequence_before_repair_plan,
         "repair dry-run should stay bounded and should not change canonical lineage");

  for (int index = 1; index <= 2; ++index) {
    store.WriteBlock(nlohmann::json{
      {"block_id", "zz-markdown-page." + std::to_string(index)},
      {"knowledge_id", "knowledge.zz-markdown-page." + std::to_string(index)},
      {"title", index == 1 ? "Звіт 2025" : "План 2025"},
      {"body", std::string(2048, static_cast<char>('a' + index))},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
    });
  }
  const auto bounded_markdown = store.MarkdownExport(nlohmann::json{
    {"scope_ids", nlohmann::json::array({"scope.default"})},
    {"start_after", "blocks:zz-markdown-page.0"},
    {"limit", 2},
    {"max_output_bytes", 1024},
  });
  Expect(bounded_markdown.value("files", nlohmann::json::array()).size() == 1 &&
             bounded_markdown.value("output_limit_reached", false) &&
             bounded_markdown.value("output_bytes", std::size_t{0}) > 1024 &&
             !bounded_markdown.value("complete", true) &&
             bounded_markdown.value("next_cursor", std::string{}) ==
               "blocks:zz-markdown-page.1",
         "markdown export should stop before it exceeds the bounded response budget");
  const auto continued_markdown = store.MarkdownExport(nlohmann::json{
    {"scope_ids", nlohmann::json::array({"scope.default"})},
    {"start_after", bounded_markdown.value("next_cursor", std::string{})},
    {"limit", 2},
    {"max_output_bytes", 1024},
  });
  Expect(continued_markdown.value("files", nlohmann::json::array()).size() == 1 &&
             continued_markdown.value("next_cursor", std::string{}) ==
               "blocks:zz-markdown-page.2",
         "markdown export should resume from its continuation cursor");

  Expect(bounded_markdown.at("files").at(0).at("path") !=
             continued_markdown.at("files").at(0).at("path"),
         "different blocks must have different export paths across pages");

  const auto markdown = store.MarkdownExport(nlohmann::json{
                                                            {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                            });
  Expect(!markdown.value("files", nlohmann::json::array()).empty(), "markdown export should produce files");
  const std::string markdown_text = markdown.dump();
  Expect(
    markdown_text.find(restricted.value("source_block_id", std::string{})) == std::string::npos,
    "markdown export warnings should not leak restricted block ids");
  Expect(
    markdown_text.find("restricted.example.internal") == std::string::npos,
    "markdown export should not leak restricted content");
  Expect(
    markdown.at("files").front().value("content", std::string{}).find("related:") != std::string::npos,
    "markdown export should include Obsidian-compatible frontmatter");

  const auto import = store.MarkdownImport(nlohmann::json{
                                                          {"plane_id", "plane-test"},
                                                          {"capsule_id", "cap-test"},
                                                          {"files",
                                                           nlohmann::json::array({nlohmann::json{
                                                             {"path", "Imported.md"},
                                                             {"content", "# Imported\n\nImported proposal body."},
                                                             {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                             }})},
                                                          });
  Expect(
    !import.value("accepted_for_review", nlohmann::json::array()).empty(),
    "markdown import should create proposals");

  const TempStoreDirectory protected_temp_store;
  const auto protected_store_path = protected_temp_store.StorePath();
  naim::knowledge_runtime::KnowledgeStore protected_store(protected_store_path, true);
  protected_store.Open();
  protected_store.WriteOverlay(nlohmann::json{
                                              {"plane_id", "env-protected-plane"},
                                              {"capsule_id", "env-private-cap"},
                                              {"change_type", "claim_add"},
                                              {"base_versions", nlohmann::json::object()},
                                              {"proposed_blocks",
                                               nlohmann::json::array({nlohmann::json{
                                                 {"knowledge_id", "knowledge.env-protected"},
                                                 {"title", "Env Protected Claim"},
                                                 {"body", "Runtime protected plane data stays isolated."},
                                                 {"scope_ids", nlohmann::json::array({"scope.default"})},
                                                 }})},
                                              });
  const auto env_protected_merge = protected_store.TriggerReplicaMerge(nlohmann::json{
                                                                                      {"plane_id", "env-protected-plane"},
                                                                                      {"capsule_id", "env-private-cap"},
                                                                                      });
  Expect(
    env_protected_merge.value("status", std::string{}) == "skipped",
    "protected runtime should skip replica merge into the common vault");


  std::cout << "ok: knowledge-store-integration\n";

}

void StorageCompressionTest() {
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::RocksDbJsonRepository repository(temp_store.StorePath());
  repository.Open();
  const std::string repetitive_value(64U * 1024U, 'a');
  for (std::size_t index = 0; index < 512; ++index) {
    repository.PutRaw("compression-test:" + std::to_string(index), repetitive_value);
  }
  const auto result = repository.CompactStorage();
  const auto after = result.value("after", nlohmann::json::object());
  Expect(result.value("status", std::string{}) == "completed",
         "knowledge storage compaction should complete");
  Expect(after.value("configured_compression", std::string{}) == "lz4" &&
             after.value("configured_bottommost_compression", std::string{}) == "zstd-1",
         "knowledge storage should report its compression profile");
  Expect(after.value("total_sst_bytes", 0ULL) < 4ULL * 1024ULL * 1024ULL,
         "knowledge bottommost compaction should compress repetitive values");
  const auto repeated = repository.CompactStorage();
  Expect(repeated.value("status", std::string{}) == "skipped" &&
             repeated.value("reason", std::string{}) ==
                 "compression_profile_already_applied",
         "knowledge storage should not repeat a completed compression migration");
  const auto forced = repository.CompactStorage(true);
  Expect(forced.value("status", std::string{}) == "completed" &&
             forced.value("forced", false),
         "confirmed maintenance should be able to reclaim deleted storage after migration");
}

void LogSegmentIdempotencyRestartTest() {
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  const auto payload = nlohmann::json{
    {"scope_ids", nlohmann::json::array({"sentinel"})},
    {"segments", nlohmann::json::array({nlohmann::json{
      {"id", "seg-restart-idempotency"},
      {"watcher_id", "watcher-restart"},
      {"source", "journald"},
      {"first_sequence", 1},
      {"last_sequence", 256},
      {"content_hash", "segment-restart-hash"},
      {"events", nlohmann::json::array({nlohmann::json{{"body", "restart event"}}})},
    }})},
  };
  naim::knowledge::KnowledgeSequence committed_sequence = 0;
  {
    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    const auto first = store.WriteLogSegments(payload);
    Expect(first["idempotency"].value("durable_probes", 0) == 1 &&
             first["idempotency"].value("sequence_fast_path_segments", 1) == 0,
           "a Watcher without a durable sequence frontier should bootstrap through exact lookup");
    committed_sequence = store.Status("kv-restart").value(
      "latest_event_sequence", naim::knowledge::KnowledgeSequence{0});
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    Expect(repository.GetRaw("meta:lineage_verified_sequence") ==
             std::optional<std::string>(std::to_string(committed_sequence)),
           "event commits should persist the verified lineage checkpoint atomically");
    const auto watcher_sequence = repository.GetJson(
      naim::knowledge_runtime::KnowledgeStoreKeys::SentinelWatcherSequenceKey("watcher-restart"));
    Expect(watcher_sequence.has_value() &&
             watcher_sequence->value("watcher_id", std::string{}) == "watcher-restart" &&
             watcher_sequence->value("last_sequence", 0ULL) == 256,
           "the verified Watcher sequence frontier should persist with the segment transaction");
  }
  {
    naim::knowledge_runtime::KnowledgeStore reopened(store_path);
    reopened.Open();
    const auto replay = reopened.WriteLogSegments(payload);
    Expect(replay["accepted"][0].value("idempotent", false),
           "reopened store should resolve Sentinel segment idempotency from RocksDB");
    Expect(replay["idempotency"].value("durable_probes", 0) == 1 &&
             replay["idempotency"].value("sequence_fast_path_segments", 1) == 0,
           "a replay at the durable frontier should retain exact RocksDB idempotency validation");
    Expect(reopened.Status("kv-restart").value("latest_event_sequence", 0) ==
             committed_sequence,
           "replayed segment after restart must not extend the event chain");

    auto new_segment = payload.at("segments").front();
    new_segment["id"] = "seg-restart-new";
    new_segment["first_sequence"] = 257;
    new_segment["last_sequence"] = 512;
    new_segment["content_hash"] = "segment-restart-new-hash";
    const auto mixed = reopened.WriteLogSegments(nlohmann::json{
      {"scope_ids", nlohmann::json::array({"sentinel"})},
      {"segments", nlohmann::json::array({payload.at("segments").front(), new_segment})},
    });
    Expect(mixed["accepted"][0].value("idempotent", false),
           "batched RocksDB lookup should identify an existing segment");
    Expect(!mixed["accepted"][1].value("idempotent", true),
           "batched RocksDB lookup should admit a new segment in the same request");
    Expect(mixed["idempotency"].value("durable_probes", 0) == 1 &&
             mixed["idempotency"].value("sequence_fast_path_segments", 0) == 1,
           "only the strictly newer non-overlapping range should bypass durable block probes");
    Expect(reopened.Status("kv-restart").value("latest_event_sequence", 0) ==
             committed_sequence + 2,
           "mixed replay batch should append events only for its new segment");

    auto out_of_order = payload.at("segments").front();
    out_of_order["id"] = "seg-restart-out-of-order";
    out_of_order["first_sequence"] = 128;
    out_of_order["last_sequence"] = 192;
    out_of_order["content_hash"] = "segment-restart-out-of-order-hash";
    const auto out_of_order_result = reopened.WriteLogSegments(nlohmann::json{
      {"scope_ids", nlohmann::json::array({"sentinel"})},
      {"segments", nlohmann::json::array({out_of_order})},
    });
    Expect(out_of_order_result["idempotency"].value("durable_probes", 0) == 1 &&
             !out_of_order_result["accepted"][0].value("idempotent", true),
           "an out-of-order overlapping range should use exact lookup before admission");
    const auto after_out_of_order =
      reopened.Status("kv-restart").value("latest_event_sequence", 0);
    const auto out_of_order_replay = reopened.WriteLogSegments(nlohmann::json{
      {"scope_ids", nlohmann::json::array({"sentinel"})},
      {"segments", nlohmann::json::array({out_of_order})},
    });
    Expect(out_of_order_replay["accepted"][0].value("idempotent", false) &&
             reopened.Status("kv-restart").value("latest_event_sequence", 0) ==
               after_out_of_order,
           "an out-of-order segment replay should remain idempotent");

    auto legacy = payload.at("segments").front();
    legacy["id"] = "seg-restart-legacy-sequence";
    legacy.erase("first_sequence");
    legacy.erase("last_sequence");
    legacy["content_hash"] = "segment-restart-legacy-sequence-hash";
    const auto legacy_result = reopened.WriteLogSegments(nlohmann::json{
      {"scope_ids", nlohmann::json::array({"sentinel"})},
      {"segments", nlohmann::json::array({legacy})},
    });
    Expect(legacy_result["idempotency"].value("durable_probes", 0) == 1,
           "legacy segments without sequence bounds should never use the append fast path");
  }
}

void LegacyLineageBaselineMigrationTest() {
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  constexpr naim::knowledge::KnowledgeSequence legacy_sequence = 25000000;
  const std::string legacy_head_event =
    R"({"event_id":"legacy-head","type":"legacy-import"})";
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    repository.PutRaw("meta:latest_event_sequence", std::to_string(legacy_sequence));
    repository.PutRaw(
      naim::knowledge_runtime::KnowledgeStoreKeys::EventKey(legacy_sequence),
      legacy_head_event);
  }

  const auto started_at = std::chrono::steady_clock::now();
  std::string imported_hash;
  {
    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    const auto elapsed = std::chrono::steady_clock::now() - started_at;
    Expect(elapsed < std::chrono::seconds(5),
           "legacy lineage import should not scan the complete event range");
    const auto status = store.Status("kv-legacy-import");
    imported_hash = status.value("head_event_hash", std::string{});
    Expect(status.value("latest_event_sequence", 0) == legacy_sequence,
           "legacy lineage import should retain the latest sequence");
    Expect(!imported_hash.empty(),
           "legacy lineage import should create a cryptographic head baseline");
    const auto baseline = status.value("lineage_baseline", nlohmann::json::object());
    Expect(baseline.value("mode", std::string{}) == "imported-head" &&
             baseline.value("event_sequence", 0) == legacy_sequence &&
             baseline.value("verification_scope", std::string{}) == "head-event-only",
           "legacy lineage status should disclose the imported-head verification scope");
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    Expect(repository.GetRaw("meta:lineage_verified_sequence") ==
             std::optional<std::string>(std::to_string(legacy_sequence)),
           "legacy lineage import should persist its checkpoint atomically");
    Expect(!repository.GetRaw("meta:event_chain_hash:1").has_value(),
           "legacy lineage import should not synthesize historical event hashes");
  }
  {
    naim::knowledge_runtime::KnowledgeStore reopened(store_path);
    reopened.Open();
    Expect(reopened.Status("kv-legacy-reopen").value("head_event_hash", std::string{}) ==
             imported_hash,
           "legacy lineage baseline should remain stable after restart");
  }
}

void LightweightIndexTest() {
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  std::string many_terms;
  many_terms.reserve(20000);
  for (int index = 0; index < 2000; ++index) {
    many_terms += "term" + std::to_string(index) + " ";
  }
  many_terms += std::string(1024, 'z');
  {
    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    store.WriteBlock(nlohmann::json{
      {"block_id", "large-index-test"},
      {"knowledge_id", "knowledge.large-index-test"},
      {"title", "Large searchable payload"},
      {"body", "index marker"},
      {"payload", std::string(1024U * 1024U, 'x')},
      {"scope_ids", nlohmann::json::array({"scope.large"})},
    });
    store.WriteBlock(nlohmann::json{
      {"block_id", "bounded-index-test"},
      {"knowledge_id", "knowledge.bounded-index-test"},
      {"title", "Bounded searchable payload"},
      {"body", many_terms},
      {"scope_ids", nlohmann::json::array({"scope.large"})},
    });
    bool oversized_query_rejected = false;
    try {
      (void)store.Search(nlohmann::json{{"query", std::string(65U * 1024U, 'q')}});
    } catch (const std::runtime_error&) {
      oversized_query_rejected = true;
    }
    Expect(oversized_query_rejected, "search should reject queries above the fixed size limit");
  }

  naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
  repository.Open();
  const auto terms = repository.ScanRaw("terms:");
  const auto one_term_key = repository.ScanKeys("terms:", 1);
  const auto acl = repository.GetRaw("acl:scope.large:large-index-test");
  Expect(!terms.empty() &&
           std::all_of(terms.begin(), terms.end(), [](const auto& row) {
             return row.second.size() < 256;
           }),
         "term indexes should store lightweight block references");
  Expect(one_term_key.size() == 1,
         "bounded key scans should stop at the requested candidate limit");
  Expect(acl.has_value() && acl->size() < 256,
         "ACL indexes should store a lightweight block reference");
  const auto bounded_terms =
      naim::knowledge_runtime::KnowledgeTextProcessor::TermsForBlock(nlohmann::json{
        {"title", "Bounded searchable payload"},
        {"body", many_terms},
      });
  Expect(bounded_terms.size() <= 1024 &&
             std::all_of(bounded_terms.begin(), bounded_terms.end(), [](const auto& term) {
               return term.size() <= 128;
             }),
         "one block should not allocate or persist an unlimited term set");
}

void UnicodeIndexUpgradeTest() {
  const TempStoreDirectory temp_store;
  const auto path = temp_store.StorePath();
  {
    naim::knowledge_runtime::KnowledgeStore store(path);
    store.Open();
    store.WriteBlock({{"block_id", "upgrade"}, {"knowledge_id", "upgrade"},
                      {"plane_id", "docs"}, {"body", "«Пошук»"}});
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(path);
    repository.Open();
    rocksdb::WriteBatch batch;
    batch.Delete("terms:пошук:upgrade");
    for (const auto& key : repository.ScanRetrievalKeys("", 100)) {
      repository.DeleteRetrieval(batch, key);
    }
    repository.Write(batch, "simulate a version 3 index without folded keys");
    repository.PutRaw("meta:retrieval_index_version", "3");
  }
  naim::knowledge_runtime::KnowledgeStore store(path);
  store.Open();
  for (const auto* plane : {"", "docs"}) {
    Expect(store.Search({{"query", "пошук"}, {"plane_id", plane}}).at("results").size() == 1,
           "upgrading version 3 must populate Unicode term indexes");
  }
}

void UnicodeAndFrequentTermsTest() {
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
  store.Open();
  const auto add = [&](const std::string& id, const std::string& text) {
    store.WriteBlock({{"block_id", id}, {"knowledge_id", id}, {"plane_id", "docs"},
                      {"body", text}});
  };
  add("unicode", "Відпустка «Довідник» Отпуск");
  for (const auto* query : {"відпустка", "ДОВІДНИК", "отпуск"}) {
    Expect(store.Search({{"query", query}}).at("results").size() == 1,
           "UTF-8 case and quotation marks must not hide a matching word");
  }
  for (const auto* term : {"restart", "training", "server"}) {
    for (int i = 0; i < 180; ++i) add(std::string(term) + std::to_string(i), term);
  }
  add("z-complete", "restart training server");
  for (const auto* plane : {"", "docs"}) {
    const auto result = store.Search({{"query", "restart training server"},
                                      {"plane_id", plane}, {"limit", 1}});
    Expect(result.at("results").at(0).at("block_id") == "z-complete",
           "a complete match must outrank early single-term entries");
  }
}

void PlaneScopedRetrievalTest() {
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  naim::knowledge_runtime::KnowledgeStore store(store_path);
  store.Open();

  store.WriteBlock(nlohmann::json{
    {"block_id", "plane-a-weather"},
    {"knowledge_id", "knowledge.plane-a-weather"},
    {"plane_id", "plane-a"},
    {"title", "Current weather"},
    {"body", "The weather is clear."},
  });
  store.WriteBlock(nlohmann::json{
    {"block_id", "plane-b-weather"},
    {"knowledge_id", "knowledge.plane-b-weather"},
    {"plane_id", "plane-b"},
    {"title", "Current weather"},
    {"body", "The weather is rainy."},
  });
  store.WriteBlock(nlohmann::json{
    {"block_id", "unowned-weather"},
    {"knowledge_id", "knowledge.unowned-weather"},
    {"title", "Current weather"},
    {"body", "This administrative record has no plane owner."},
  });

  const auto plane_a = store.Search(nlohmann::json{
    {"plane_id", "plane-a"},
    {"query", "current weather"},
  });
  const auto plane_a_dump = plane_a.dump();
  Expect(plane_a_dump.find("plane-a-weather") != std::string::npos,
         "plane retrieval should return records owned by the current plane");
  Expect(plane_a_dump.find("plane-b-weather") == std::string::npos,
         "plane retrieval must not return records owned by another plane");
  Expect(plane_a_dump.find("unowned-weather") == std::string::npos,
         "plane retrieval must not treat unowned records as global context");

  const auto selected = store.Search(nlohmann::json{
    {"plane_id", "plane-a"},
    {"query", ""},
    {"selected_knowledge_ids", nlohmann::json::array({"knowledge.unowned-weather"})},
  });
  Expect(selected.dump().find("unowned-weather") != std::string::npos,
         "an explicitly selected knowledge id should remain available to a plane");

  store.WriteBlock(nlohmann::json{
    {"block_id", "plane-a-weather"},
    {"knowledge_id", "knowledge.plane-a-weather"},
    {"plane_id", "plane-a"},
    {"version_id", "v2"},
    {"title", "Current climate"},
    {"body", "The climate observation replaced the weather wording."},
  });
  const auto stale_term = store.Search(nlohmann::json{
    {"plane_id", "plane-a"},
    {"query", "clear"},
  });
  Expect(stale_term.dump().find("plane-a-weather") == std::string::npos,
         "updating a block should remove stale plane retrieval keys");

  const auto no_hit_started = std::chrono::steady_clock::now();
  const auto no_hit = store.Context(nlohmann::json{
    {"plane_id", "plane-a"},
    {"query", "term-that-does-not-exist"},
    {"token_budget", 1200},
  });
  const auto no_hit_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::steady_clock::now() - no_hit_started).count();
  Expect(no_hit.value("context", nlohmann::json::array()).empty(),
         "plane no-hit context should be empty");
  Expect(no_hit_ms < 500,
         "plane no-hit context should use the bounded retrieval index");

  const auto status = store.Status("kv-test");
  Expect(status.value("retrieval_index_version", 0) == 4 &&
         status.value("retrieval_index_state", std::string{}) == "ready",
         "knowledge status should advertise the ready retrieval index contract");
}

void ScopedCandidateIsolationTest() {
  const TempStoreDirectory temp;
  const auto path = temp.StorePath();
  auto query = nlohmann::json{{"plane_id", "shared"}, {"query", "needle"},
                             {"scope_id", "allowed"}, {"limit", 1}};
  {
    naim::knowledge_runtime::KnowledgeStore store(path);
    store.Open();
    for (int i = 0; i < 160; ++i) {
      const auto id = "a-private-" + std::to_string(i);
      store.WriteBlock(nlohmann::json{{"block_id", id}, {"knowledge_id", id},
        {"plane_id", "shared"}, {"body", "needle"},
        {"scope_ids", nlohmann::json::array({"other"})}});
    }
    auto target = nlohmann::json{{"block_id", "z-allowed"}, {"knowledge_id", "z-allowed"},
      {"plane_id", "shared"}, {"body", "needle"},
      {"scope_ids", nlohmann::json::array({"allowed"})}};
    store.WriteBlock(target);
    const auto result = store.Search(query).at("results");
    Expect(result.size() == 1 && result.front().value("block_id", "") == "z-allowed",
           "unrelated scopes must not consume candidate or result limits");
    auto other = query; other["scope_id"] = "absent";
    Expect(store.Search(other).at("results").empty(),
           "plane scope search must not expose other scopes through redacted identifiers");
    target["version_id"] = "v2";
    target["scope_ids"] = nlohmann::json::array({"other"});
    store.WriteBlock(target);
    Expect(store.Search(query).at("results").empty(),
           "scope change must remove old scoped retrieval keys");
    target["version_id"] = "v3";
    target["scope_ids"] = nlohmann::json::array({"allowed"});
    store.WriteBlock(target);
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(path);
    repository.Open();
    rocksdb::WriteBatch batch;
    for (const auto& key : repository.ScanRetrievalKeys("s:", 10000))
      repository.DeleteRetrieval(batch, key);
    repository.Write(batch, "simulate pre-scope index");
    repository.PutRaw("meta:retrieval_index_version", "2");
  }
  {
    naim::knowledge_runtime::KnowledgeStore store(path);
    store.Open();
    const auto result = store.Search(query).at("results");
    Expect(result.size() == 1 && result.front().value("block_id", "") == "z-allowed",
           "opening a legacy store must rebuild scoped retrieval keys");
    store.DeleteBlock("z-allowed", nlohmann::json{{"reason", "test"}});
    Expect(store.Search(query).at("results").empty(),
           "deleting a block must remove scoped retrieval keys");
  }
}

// All terms of one scope have the same fixed prefix. A scan must stay in the
// range of its term, also if the term has no keys.
void RetrievalScanStaysInItsTermTest() {
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::RocksDbJsonRepository repository(temp_store.StorePath());
  repository.Open();
  const std::string scope =
      "s:" + std::string(64, 'a') + ":" + std::string(64, 'b') + ":t:";
  const auto term = [&](char digit) { return scope + std::string(64, digit) + ":"; };
  constexpr int kOtherKeys = 2000;
  rocksdb::WriteBatch batch;
  repository.PutRetrieval(batch, term('2') + "block", "1");
  for (int index = 0; index < kOtherKeys; ++index) {
    // These are after the missing term "1" and the term "2".
    repository.PutRetrieval(batch, term('3') + std::to_string(index), "1");
    repository.PutRetrieval(batch, term('4') + std::to_string(index), "1");
  }
  repository.Write(batch, "write scan test keys");
  rocksdb::WriteBatch deletions;
  for (int index = 0; index < kOtherKeys; ++index)
    repository.DeleteRetrieval(deletions, term('3') + std::to_string(index));
  repository.Write(deletions, "delete scan test keys");

  rocksdb::SetPerfLevel(rocksdb::PerfLevel::kEnableCount);
  const auto scan = [&](char digit) {
    rocksdb::get_perf_context()->Reset();
    return repository.ScanRetrievalKeys(term(digit), 128);
  };
  const auto steps = [] {
    const auto* context = rocksdb::get_perf_context();
    return context->next_on_memtable_count + context->internal_key_skipped_count +
           context->internal_delete_skipped_count;
  };
  const auto missing = scan('1');
  const auto missing_steps = steps();
  const auto found = scan('2');
  const auto found_steps = steps();
  const auto full = scan('4');
  rocksdb::SetPerfLevel(rocksdb::PerfLevel::kDisable);
  Expect(missing.empty() && missing_steps < 20,
         "a scan for a missing term read other terms: " +
             std::to_string(missing_steps));
  Expect(found.size() == 1 && found.front() == term('2') + "block" &&
             found_steps < 20,
         "a scan read other terms or their deletion marks: " +
             std::to_string(found_steps));
  Expect(full.size() == 128, "a scan did not obey its limit");
}

void RecalculatingUsageIndicesTest() {
  // ==========================================================================
  // INTEGRATION TEST: Usage Indexing & Heavy Compaction Flow
  // ==========================================================================

  std::cout << "[RUN] Starting integration test for data indexing and compaction...\n";

  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  std::filesystem::remove_all(store_path);

  naim::knowledge_runtime::KnowledgeStore store(store_path);
  store.Open();
  Expect(
    store.Status("kv-test").value("storage_engine", std::string{}) == "rocksdb",
    "canonical store should report rocksdb storage");


  auto get_dir_size = [](const std::filesystem::path& path) -> std::size_t {
    std::size_t total_size = 0;
    const auto target_dir = path;
    if (std::filesystem::exists(target_dir)) {
      for (const auto& entry : std::filesystem::recursive_directory_iterator(target_dir)) {
        if (entry.is_regular_file()) {
          total_size += entry.file_size();
        }
      }
    }
    return total_size;
  };

  const std::size_t baseline_size = get_dir_size(store_path);

  // Step 1: Bloat the database with heavy payload blocks
  // Generate about 50 MiB of incompressible data across 100 discrete blocks.
  const std::string oldBlockId = "heavy.load.block.0";
  const std::string secondOldBlockId = "heavy.load.block.1";

  {
    const std::size_t total_heavy_blocks = 100;

    std::cout << "[LOAD] Injecting " << total_heavy_blocks << " heavy knowledge blocks into RocksDB..." << std::endl;

    for (std::size_t i = 0; i < total_heavy_blocks; ++i) {
      std::string heavy_payload(i * 10 * 1024, '\0');
      std::uint32_t state = static_cast<std::uint32_t>(i + 1U);
      for (char& byte : heavy_payload) {
        state ^= state << 13U;
        state ^= state >> 17U;
        state ^= state << 5U;
        static constexpr char alphabet[] =
          "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
        byte = alphabet[state % (sizeof(alphabet) - 1U)];
      }


      store.WriteBlock(nlohmann::json{
                                      {"block_id", "heavy.load.block." + std::to_string(i)},
                                      {"knowledge_id", "knowledge.heavy.load." + std::to_string(i)},
                                      {"title", "Compaction Test Load Item"},
                                      {"body", heavy_payload}, // Using 'body' to align with your canonical schema
                                      {"scope_ids", nlohmann::json::array({"scope.default"})},
                                      });

      // make super old block and deprecated
      if (i <= 1) {

        store.UpdateHead("knowledge.heavy.load." + std::to_string(i),
                         nlohmann::json{
                                        {"head_block_id", "heavy.load.block." + std::to_string(i)},
                                        {"knowledge_id", "knowledge.heavy.load." + std::to_string(i)},
                                        {"updated_at_utc", 1000},
                                        {"created_at_utc", 1000},
                                        // Keep expiry deterministic even when the cached CI build
                                        // reaches recalculation within the same wall-clock second.
                                        {"expires_at_utc", 1000},

                                        },
                         true); // this is test only case

      }

    }
  }

  {
    const std::size_t size_bloated = get_dir_size(store_path);

    std::cout << "[INFO] Storage size after bloating: " << (size_bloated / 1024 / 1024) << " MB" << std::endl;
    Expect(size_bloated > baseline_size + (35 * 1024 * 1024),
           "RocksDB engine failed to accumulate heavy data payload");

  }

  //case one the data should not be deleted
  {
    std::cout << "[INFO] Start test when there is enough memory" << std::endl;

    // Use a stable lower bound. A value derived from the current free space can
    // become stale while RocksDB flushes the test data on a nearly full host.
    store.SetRecomendetStorageSize(0);

    std::cout << "[EXEC] Calling RecalculationUsageIndexs()..." << std::endl;
    const auto sequence_before_reindex =
      store.Status("kv-test").value("latest_event_sequence", 0);
    const auto reindex_res = store.RecalculationUsageIndexs();
    // Ensure the underlying RocksDbJsonRepository returns a structural JSON response rather than failing
    Expect(!reindex_res.is_null(), "RecalculationUsageIndexs returned an invalid null state");
    Expect(reindex_res.value("status", "") == "skipped",
           "RecalculationUsageIndexs should skip a vault with sufficient free space");
    Expect(reindex_res.value("reason", "") == "sufficient_available_space",
           "RecalculationUsageIndexs should report why maintenance was skipped");
    Expect(store.Status("kv-test").value("latest_event_sequence", 0) == sequence_before_reindex,
           "a skipped usage-index pass must not append knowledge events");

    std::cout << "[EXEC] Calling CleanUnusageData()..." << std::endl;
    // Passing options matching your payload structures seen in the plane configurations
    const auto cleanup_res = store.CleanUnusageData(nlohmann::json{
      {"required_size", 0}
    });
    Expect(!cleanup_res.is_null(), "CleanUnusageData returned an invalid null state");

    // the old block should be saved
    auto status = store.ReadBlock(oldBlockId);
    Expect(status.value("status", "") != "deleted", "CleanUnusageData remove random blocks");
  }

  // case second data should free around half of havy data.
  {
    std::cout << "[INFO] Start test when there is not enough memory" << std::endl;

    const auto forced_reserve =
      store.GetAvailableSpace() + 1ULL * 1024ULL * 1024ULL * 1024ULL;
    store.SetRecomendetStorageSize(forced_reserve);

    // Step 3: Test the Re-indexing execution path
    std::cout << "[EXEC] Calling RecalculationUsageIndexs()..." << std::endl;
    const auto sequence_before_pressure_reindex =
      store.Status("kv-test").value("latest_event_sequence", 0ull);
    const auto reindex_res = store.RecalculationUsageIndexs();
    // Ensure the underlying RocksDbJsonRepository returns a structural JSON response rather than failing
    Expect(!reindex_res.is_null(), "RecalculationUsageIndexs returned an invalid null state");
    Expect(reindex_res.value("status", "") == "ok",
           "RecalculationUsageIndexs should run when the reserve is not available");
    Expect(reindex_res.value("scanned_heads", 0) > 0,
           "RecalculationUsageIndexs should scan heads under storage pressure");
    Expect(reindex_res.value("lineage_events_written", 1) == 0 &&
           store.Status("kv-test").value("latest_event_sequence", 0ull) ==
             sequence_before_pressure_reindex,
           "derived usage-index maintenance should not append canonical events");

    // Step 4: Test Data Cleanup execution path
    std::cout << "[EXEC] Calling CleanUnusageData()..." << std::endl;
    // Passing options matching your payload structures seen in the plane configurations
    const auto sequence_before_cleanup =
      store.Status("kv-test").value("latest_event_sequence", 0ull);
    for (const auto& request : {nlohmann::json::object(),
                                nlohmann::json{{"required_size", forced_reserve}},
                                nlohmann::json{{"required_size", forced_reserve}, {"apply", false}}}) {
      const auto skipped = store.CleanUnusageData(request);
      Expect(skipped.at("deleted_blocks") == 0 &&
                 store.ReadBlock(oldBlockId).value("status", "") != "deleted" &&
                 store.Status("kv-test").value("latest_event_sequence", 0ull) ==
                     sequence_before_cleanup,
             "storage pressure alone must never authorize knowledge deletion");
    }
    const auto cleanup_res = store.CleanUnusageData(nlohmann::json{
      {"required_size", forced_reserve},
      {"apply", true},
      {"limit", 1},
      {"scan_limit", 1},
    });
    Expect(!cleanup_res.is_null(), "CleanUnusageData returned an invalid null state");
    Expect(cleanup_res.value("deleted_blocks", 0) == 1 &&
           store.Status("kv-test").value("latest_event_sequence", 0ull) ==
             sequence_before_cleanup + 1,
           "emergency cleanup should delete one selected block without redundant head events");
    Expect(!cleanup_res.value("complete", true) &&
           !cleanup_res.value("next_cursor", std::string{}).empty(),
           "bounded emergency cleanup should return a continuation cursor");

    // the old block should be removed
    auto status = store.ReadBlock(oldBlockId);
    Expect(status.value("status", "") == "deleted", "CleanUnusageData do nothing");

    const auto continued_cleanup = store.CleanUnusageData(nlohmann::json{
      {"required_size", forced_reserve},
      {"apply", true},
      {"limit", 1},
      {"scan_limit", 1},
      {"start_after", cleanup_res.value("next_cursor", std::string{})},
    });
    Expect(continued_cleanup.value("deleted_blocks", 0) == 1 &&
           store.ReadBlock(secondOldBlockId).value("status", std::string{}) == "deleted",
           "emergency cleanup should resume from its continuation cursor");

  }


  std::cout << "[OK] Usage index calculation and data purge verified successfully on the live engine.\n";
  // ==========================================================================
  // INTEGRATION TEST: End of added block
  // ==========================================================================

}

void SourceIndexMaintenanceTest() {
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  const std::string source_key = "legacy-source-key";
  const std::string source_hash = "legacy-content-hash";
  const std::string source_ref = "doc://legacy-source";
  const std::string block_id = "legacy-source-block";
  const nlohmann::json source_record{
    {"source_key", source_key},
    {"source_kind", "document"},
    {"source_ref", source_ref},
    {"content_hash", source_hash},
    {"block_id", block_id},
    {"status", "accepted"},
  };
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    repository.PutJson("sources:" + source_key, source_record);
    repository.PutJson("source_hash:" + source_hash + ":" + source_key, source_record);
    repository.PutJson(
      "source_chunks:legacy-chunk",
      nlohmann::json{{"source_key", source_key}, {"text", "duplicate chunk"}});
    repository.PutJson(
      "source_claims:legacy-claim",
      nlohmann::json{{"source_key", source_key}, {"text", "duplicate claim"}});
  }
  {
    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    const auto sequence_before =
      store.Status("source-maintenance").value("latest_event_sequence", 0ull);
    const auto planned = store.Cleanup(nlohmann::json{{"apply", false}, {"limit", 10}});
    Expect(planned.value("migrated_source_records", 0) == 1 &&
               planned.value("removed_obsolete_chunks", 0) == 1 &&
               planned.value("removed_obsolete_claims", 0) == 1 &&
               store.Status("source-maintenance").value("latest_event_sequence", 0ull) ==
                 sequence_before,
           "source maintenance dry-run should report derived migration without lineage changes");
    const auto applied = store.Cleanup(nlohmann::json{{"apply", true}, {"limit", 10}});
    Expect(applied.value("migrated_source_records", 0) == 1 &&
               applied.value("removed_obsolete_chunks", 0) == 1 &&
               applied.value("removed_obsolete_claims", 0) == 1 &&
               store.Status("source-maintenance").value("latest_event_sequence", 0ull) ==
                 sequence_before,
           "source maintenance should update only derived indexes");
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    Expect(repository.GetRaw("source_hash:" + source_hash + ":" + source_key) ==
               std::optional<std::string>(source_key) &&
               repository.GetRaw("source_by_block:" + block_id) ==
                 std::optional<std::string>(source_key) &&
               repository.GetRaw(
                 "source_by_ref:" + naim::ComputeSha256Hex(source_ref) + ":" + source_key) ==
                 std::optional<std::string>(source_key),
           "source maintenance should create compact direct indexes");
    Expect(repository.ScanRaw("source_chunks:").empty() &&
               repository.ScanRaw("source_claims:").empty(),
           "source maintenance should remove unused extracted-content copies");
  }
}

void RestoredRecordsSurviveCleanupTest() {
  using nlohmann::json;
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  const json block{{"block_id", "restored"}, {"body", "Restoration test content"}};
  const json relation{{"relation_id", "restored-edge"}, {"from_block_id", "restored"},
                      {"to_block_id", "peer"}, {"type", "related"}};
  const json request{{"source_kind", "document"}, {"source_ref", "doc://restored"},
                     {"content", "Restored source content"}};
  std::string source_key;
  std::string old_source_id;
  std::string new_source_id;
  json block_tombstone;
  json relation_tombstone;
  json source_tombstone;
  {
    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    store.WriteBlock(block);
    store.WriteBlock({{"block_id", "peer"}, {"body", "Relation target"}});
    block_tombstone = store.ReadBlock("restored").at("block");
    block_tombstone["deleted"] = true;
    store.DeleteBlock("restored", json::object());
    store.WriteBlock(block);

    relation_tombstone = store.WriteRelation(relation).at("relation");
    relation_tombstone["deleted"] = true;
    store.DeleteRelation("restored-edge", json::object());
    store.WriteRelation(relation);

    const auto first = store.IngestSource(request);
    old_source_id = first.at("source_block_id").get<std::string>();
    const auto deleted = store.DeleteSource(old_source_id, json::object());
    source_key = deleted.at("source_key").get<std::string>();
    const auto restored = store.IngestSource(request);
    new_source_id = restored.at("source_block_id").get<std::string>();
    Expect(restored.value("status", "") == "accepted" && new_source_id != old_source_id,
           "deleted source must be restored with a new block");
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    Expect(!repository.GetRaw("tombstones:blocks:restored") &&
               !repository.GetRaw("tombstones:relations:restored-edge") &&
               !repository.GetRaw("tombstones:sources:" + source_key),
           "restoring records must clear their old deletion markers");
    source_tombstone = repository.GetJson("sources:" + source_key).value();
    source_tombstone["deleted"] = true;
    source_tombstone["block_id"] = old_source_id;
    repository.PutJson("tombstones:blocks:restored", block_tombstone);
    repository.PutJson("tombstones:relations:restored-edge", relation_tombstone);
    repository.PutJson("tombstones:sources:" + source_key, source_tombstone);
  }
  {
    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    store.Cleanup(json{{"apply", true}});
    Expect(store.ReadBlock("restored").contains("block") &&
               !store.Search({{"query", "restoration"}}).at("results").empty(),
           "a stale block tombstone must not remove the restored block or its terms");
    Expect(store.Neighbors("restored").at("neighbors").size() == 1,
           "a stale relation tombstone must not remove the restored relation");
    Expect(store.ReadBlock(old_source_id).value("error", "") == "not_found",
           "cleanup must still purge a block that remains deleted");
    const auto duplicate = store.IngestSource(request);
    Expect(duplicate.value("status", "") == "duplicate" &&
               duplicate.value("source_block_id", "") == new_source_id,
           "a stale source tombstone must not remove the restored source or its indexes");
  }
}

void IngestSourceRequiresLiveBlockAndMatchingScopesTest() {
  using nlohmann::json;
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
  store.Open();
  const json request{{"source_kind", "document"}, {"source_ref", "doc://reingest"},
                     {"content", "Source content for repeated ingestion"}};

  const auto first = store.IngestSource(request);
  const auto first_id = first.at("source_block_id").get<std::string>();
  store.DeleteBlock(first_id, json::object());
  const auto restored = store.IngestSource(request);
  const auto restored_id = restored.at("source_block_id").get<std::string>();
  Expect(restored.value("status", "") == "accepted" && restored_id != first_id,
         "a source with a deleted block must be accepted again");
  Expect(store.DeleteSource(first_id, json::object()).value("error", "") == "not_found",
         "the old block ID must not resolve to the restored source");

  store.DeleteBlock(restored_id, json::object());
  store.Cleanup(json{{"apply", true}});
  Expect(store.ReadBlock(restored_id).value("error", "") == "not_found",
         "cleanup must physically purge the deleted block");
  const auto after_cleanup = store.IngestSource(request);
  Expect(after_cleanup.value("status", "") == "accepted",
         "a source with a missing block must be accepted again");

  auto scoped = request;
  scoped["scope_ids"] = {"scope.alpha", "scope.beta"};
  const auto scoped_source = store.IngestSource(scoped);
  Expect(scoped_source.value("status", "") == "accepted" &&
             scoped_source.at("source_block_id") != after_cleanup.at("source_block_id"),
         "a different set of scopes must get its own source block");

  scoped["source_ref"] = "doc://same-content";
  scoped["scope_ids"] = {"scope.beta", "scope.alpha", "scope.beta"};
  const auto duplicate = store.IngestSource(scoped);
  Expect(duplicate.value("status", "") == "duplicate" &&
             duplicate.at("source_block_id") == scoped_source.at("source_block_id"),
         "matching scope sets must deduplicate identical content independent of order");

  scoped["scope_ids"] = {"scope.beta"};
  Expect(store.IngestSource(scoped).value("status", "") == "accepted",
         "overlapping scopes must not suppress ingestion under a distinct scope set");
}

void SearchUsesCurrentSourceRevisionTest() {
  using nlohmann::json;
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  const auto request = [](const std::string& ref, const std::string& content) {
    return json{{"source_kind", "document"}, {"source_ref", ref}, {"content", content}};
  };
  const auto original = request("doc://revisions", "revisioncommon oldrevisionword");
  const auto updated = request("doc://revisions", "revisioncommon newrevisionword");
  std::string original_id;
  std::string updated_id;
  std::string other_scope_id;
  {
    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    original_id = store.IngestSource(original).at("source_block_id").get<std::string>();
    const auto other_ref = request("doc://other-reference", "revisioncommon newrevisionword");
    Expect(store.IngestSource(other_ref).value("status", "") == "accepted",
           "a different reference can already contain the new source content");
    const auto accepted = store.IngestSource(updated);
    Expect(accepted.value("status", "") == "accepted",
           "another source with the same content must not suppress a revision");
    updated_id = accepted.at("source_block_id").get<std::string>();

    auto scoped = request("doc://revisions", "scopedrevisionword");
    scoped["scope_ids"] = {"scope.alpha", "scope.beta"};
    other_scope_id = store.IngestSource(scoped).at("source_block_id").get<std::string>();
    scoped["scope_ids"] = {"scope.beta", "scope.alpha", "scope.beta"};
    Expect(store.IngestSource(scoped).at("source_block_id") == other_scope_id,
           "scope order and repeated scopes must not create another revision");

    const auto duplicate = store.IngestSource(updated);
    const auto replay = store.IngestSource(original);
    Expect(duplicate.value("status", "") == "duplicate" &&
               duplicate.at("source_block_id") == updated_id &&
               replay.value("status", "") == "duplicate" &&
               replay.at("source_block_id") == original_id,
           "identical and historical revisions must deduplicate without moving the current revision");
    store.WriteRelation({{"relation_id", "historical-source-reference"},
                         {"from_block_id", updated_id}, {"to_block_id", original_id}});
    Expect(store.Search({{"query", "oldrevisionword"}}).at("results").empty(),
           "a query matching only old content must omit the superseded source");
    const auto results = store.Search({{"query", "revisioncommon"}}).at("results");
    Expect(results.dump().find(updated_id) != std::string::npos &&
               results.dump().find(original_id) == std::string::npos,
           "a query matching both revisions must return the current source");
    const auto context = store.Context({{"query", "newrevisionword"}, {"token_budget", 6000},
                                        {"include_graph", true}, {"max_graph_depth", 1}});
    bool has_current_context = false;
    bool has_historical_context = false;
    for (const auto& entry : context.at("context")) {
      has_current_context |= entry.at("block_id") == updated_id;
      has_historical_context |= entry.at("block_id") == original_id;
    }
    Expect(has_current_context && !has_historical_context,
           "graph expansion must not add superseded source content to model context");
    Expect(store.ReadBlock(original_id).contains("block"),
           "direct reads must retain the original revision for history");
  }
  for (const bool rebuild_legacy_index : {false, true}) {
    if (rebuild_legacy_index) {
      naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
      repository.Open();
      rocksdb::WriteBatch batch;
      batch.Delete("meta:source_revision_index_version");
      for (const auto& key : repository.ScanKeys("source_current:", 16)) {
        batch.Delete(key);
      }
      repository.Write(batch, "simulate a store without a source revision index");
    }

    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    Expect(store.Search({{"query", "oldrevisionword"}}).at("results").empty(),
           "opening an existing store must retain or rebuild the current revision");
    const auto scoped = store.Search({{"query", "scopedrevisionword"},
                                       {"scope_ids", {"scope.alpha", "scope.beta"}}}).at("results");
    Expect(scoped.dump().find(other_scope_id) != std::string::npos &&
               store.Search({{"query", "revisioncommon"}}).at("results").dump().find(updated_id) !=
                   std::string::npos,
           "two source histories with different scopes must remain independent after reopening");
  }
}

void TermRangeRebuildTest() {
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    rocksdb::WriteBatch batch;
    for (int index = 0; index < 25000; ++index) {
      batch.Put(
        "terms:legacy-range:" + std::to_string(index),
        nlohmann::json{{"block_id", "missing-" + std::to_string(index)}}.dump());
    }
    for (int index = 0; index < 2500; ++index) {
      const auto block_id = "legacy-raw." + std::to_string(index);
      const auto reference = nlohmann::json{{"block_id", block_id}}.dump();
      batch.Put(
        "blocks:" + block_id,
        nlohmann::json{
          {"block_id", block_id},
          {"knowledge_id", "knowledge." + block_id},
          {"title", "Legacy bulk exact record"},
          {"body", "legacybulktermmarker"},
          {"type", "bulk-exact"},
          {"text_index_mode", "full"},
          {"scope_ids", nlohmann::json::array({"scope.default"})},
        }.dump());
      batch.Put("terms:legacybulktermmarker:" + block_id, reference);
    }
    repository.Write(batch, "prepare legacy term range test");
  }
  {
    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    store.WriteBlock(nlohmann::json{
      {"block_id", "term-range-excluded"},
      {"knowledge_id", "knowledge.term-range-excluded"},
      {"title", "Legacy Forbidden Telemetry Phrase"},
      {"body", "This legacy exact record must not return to the text index."},
      {"type", "legacy-exact"},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
    });
    store.WriteBlock(nlohmann::json{
      {"block_id", "term-range-retained"},
      {"knowledge_id", "knowledge.term-range-retained"},
      {"title", "Retained Range Search Marker"},
      {"body", "The permitted index must remain searchable after the range rebuild."},
      {"scope_ids", nlohmann::json::array({"scope.default"})},
    });
    const auto repair = store.RunRepair(nlohmann::json{
      {"apply", true},
      {"full_rebuild", true},
      {"tasks", nlohmann::json::array({"term_index"})},
      {"excluded_text_index_types", nlohmann::json::array({"legacy-exact"})},
      {"excluded_block_id_prefixes", nlohmann::json::array({"legacy-raw."})},
    });
    Expect(repair.value("term_range_cleared", false) &&
             repair.value("tasks", nlohmann::json::array()).size() == 1 &&
             repair.value("scanned_blocks", std::size_t{0}) < 1100,
           "term-only repair should skip configured block ranges without unrelated tasks");
    const auto search = store.Search(nlohmann::json{
      {"query", "retained range search marker"},
      {"scope_id", "scope.default"},
    });
    Expect(!search.value("results", nlohmann::json::array()).empty(),
           "range rebuild should restore permitted term entries");
    const auto excluded_search = store.Search(nlohmann::json{
      {"query", "legacy forbidden telemetry phrase"},
      {"scope_id", "scope.default"},
    });
    Expect(excluded_search.value("results", nlohmann::json::array()).empty(),
           "range rebuild should not restore configured legacy record types");
    const auto excluded_prefix_search = store.Search(nlohmann::json{
      {"query", "legacybulktermmarker"},
      {"scope_id", "scope.default"},
    });
    Expect(excluded_prefix_search.value("results", nlohmann::json::array()).empty(),
           "range rebuild should not restore configured legacy block ranges");
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    Expect(repository.ScanKeys("terms:legacy-range:", 1).empty(),
           "range rebuild should remove the complete obsolete term range");
    Expect(!repository.ScanKeys("terms:", 100).empty(),
           "range rebuild should keep the restored searchable term index");
  }
}

void SubjectMemoryVersionTest() {
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
  store.Open();
  const nlohmann::json initial{{"block_id", "subject-memory-version-test"},
                               {"knowledge_id", "subject-memory-version-test"},
                               {"plane_id", "plane-test"},
                               {"type", "subject_memory"},
                               {"title", "preference"},
                               {"body", "brief answers"},
                               {"scope_ids", nlohmann::json::array({"owner-test"})},
                               {"payload", {{"value", "brief answers"}}},
                               {"expected_version_id", ""}};
  const auto created = store.WriteBlock(initial);
  const auto first_version = created.at("block").at("version_id").get<std::string>();
  Expect(!first_version.empty(), "subject memory should receive a version");
  auto stale = initial;
  stale["body"] = "verbose answers";
  Expect(store.WriteBlock(stale).value("status", "") == "version_conflict",
         "stale subject memory write must be rejected");
  Expect(store.ReadBlock("subject-memory-version-test").at("block").at("body") ==
             "brief answers", "stale write must preserve the current memory");
  stale["expected_version_id"] = first_version;
  const auto updated = store.WriteBlock(stale);
  Expect(updated.at("block").at("version_id") != first_version,
         "a successful subject memory update must advance the version");
  stale["expected_version_id"] = updated.at("block").at("version_id");
  stale["payload"]["expires_at_epoch_ms"] = 0;
  const auto persistent = store.WriteBlock(stale);
  const auto persistent_search = store.Search(nlohmann::json{{"query", "verbose answers"},
      {"plane_id", "plane-test"}, {"scope_id", "owner-test"}});
  Expect(!persistent_search.at("results").empty(),
         "subject memory with zero expiry must remain searchable");
  stale["expected_version_id"] = persistent.at("block").at("version_id");
  stale["payload"]["expires_at_epoch_ms"] = 1;
  store.WriteBlock(stale);
  const auto search = store.Search(nlohmann::json{{"query", "verbose answers"},
      {"plane_id", "plane-test"}, {"scope_id", "owner-test"}});
  Expect(search.at("results").empty(), "expired subject memory must not appear in search");
}

void OwnerScopeIsolationTest() {
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
  store.Open();
  const std::string owner_a = "owner:" + std::string(64, 'a');
  const std::string owner_b = "owner:" + std::string(64, 'b');
  // More blocks of another owner than the per-term candidate limit.
  for (int i = 0; i < 160; ++i) {
    const auto id = "a-owner-b-" + std::to_string(i);
    store.WriteBlock(nlohmann::json{{"block_id", id}, {"knowledge_id", id},
                                    {"plane_id", "plane-test"}, {"body", "amber heron note"},
                                    {"scope_ids", nlohmann::json::array({owner_b})}});
  }
  store.WriteBlock(nlohmann::json{{"block_id", "z-owner-a"}, {"knowledge_id", "z-owner-a"},
                                  {"plane_id", "plane-test"}, {"type", "skill_data"},
                                  {"title", "heron key"}, {"body", "amber heron note"},
                                  {"scope_ids", nlohmann::json::array({owner_a})}});
  store.WriteBlock(nlohmann::json{{"block_id", "company-block"}, {"knowledge_id", "company-block"},
                                  {"plane_id", "plane-test"}, {"body", "amber heron company"},
                                  {"scope_ids", nlohmann::json::array({"company-a"})}});
  const auto ids = [](const nlohmann::json& results) {
    std::set<std::string> found;
    for (const auto& item : results) {
      if (item.value("mode", std::string{}) != "redacted") {
        found.insert(item.value("block_id", std::string{}));
      }
    }
    return found;
  };
  const nlohmann::json query{{"plane_id", "plane-test"}, {"query", "amber heron"}, {"limit", 5}};
  auto owned = query;
  owned["owner_scope"] = owner_a;
  const auto owner_results = ids(store.Search(owned).at("results"));
  Expect(owner_results.contains("z-owner-a") && owner_results.contains("company-block") &&
             owner_results.size() == 2,
         "the owner search sees the owner data and the unprotected plane data");
  Expect(!ids(store.Search(query).at("results")).contains("z-owner-a"),
         "a request without an owner scope must not see owner data");
  auto other = query;
  other["owner_scope"] = owner_b;
  Expect(!ids(store.Search(other).at("results")).contains("z-owner-a"),
         "another owner must not see the owner data");
  auto subject_named = query;
  subject_named["owner_scope"] = "external_subject:service:hash";
  Expect(ids(store.Search(subject_named).at("results")) ==
             std::set<std::string>{"company-block"},
         "an owner scope that is not an owner: scope is ignored");

  auto company = owned;
  company["scope_id"] = "company-a";
  const auto company_results = ids(store.Search(company).at("results"));
  Expect(company_results.contains("z-owner-a") && company_results.contains("company-block"),
         "a company-scoped request of the owner sees the owner data and the company data");
  company["scope_id"] = "company-b";
  Expect(ids(store.Search(company).at("results")) == std::set<std::string>{"z-owner-a"},
         "the owner scope does not open another company scope");
  auto company_only = query;
  company_only["scope_id"] = "company-a";
  Expect(ids(store.Search(company_only).at("results")) ==
             std::set<std::string>{"company-block"},
         "a company scope alone does not open owner data");

  auto owner_context = owned;
  owner_context["include_graph"] = false;
  const auto context = store.Context(owner_context).at("context");
  Expect(std::any_of(context.begin(), context.end(),
                     [](const nlohmann::json& item) {
                       return item.value("block_id", std::string{}) == "z-owner-a";
                     }),
         "the owner model context includes the owner data");
  auto foreign_context = owner_context;
  foreign_context["owner_scope"] = owner_b;
  const auto foreign = store.Context(foreign_context).at("context");
  Expect(std::none_of(foreign.begin(), foreign.end(),
                      [](const nlohmann::json& item) {
                        return item.value("block_id", std::string{}) == "z-owner-a";
                      }),
         "another owner model context excludes the owner data");
  auto anonymous_context = owner_context;
  anonymous_context.erase("owner_scope");
  const auto anonymous = store.Context(anonymous_context).at("context");
  Expect(std::none_of(anonymous.begin(), anonymous.end(),
                      [](const nlohmann::json& item) {
                        return item.value("block_id", std::string{}) == "z-owner-a";
                      }),
         "a model context without an owner excludes the owner data");
  auto graph = nlohmann::json{{"center_id", "z-owner-a"}, {"plane_id", "plane-test"}};
  Expect(store.GraphNeighborhood(graph).value("nodes", nlohmann::json::array()).empty(),
         "a graph read without the owner scope does not show the owner data");

  // A deleted block is absent: an identical write or a create-only write
  // makes it current again.
  const nlohmann::json value{{"block_id", "z-owner-a"}, {"knowledge_id", "z-owner-a"},
                             {"plane_id", "plane-test"}, {"type", "skill_data"},
                             {"title", "heron key"}, {"body", "amber heron note"},
                             {"scope_ids", nlohmann::json::array({owner_a})}};
  store.DeleteBlock("z-owner-a", nlohmann::json{{"reason", "test"}});
  const auto rewritten = store.WriteBlock(value);
  Expect(!rewritten.value("idempotent", false) &&
             !store.ReadBlock("z-owner-a").contains("status") &&
             ids(store.Search(owned).at("results")).contains("z-owner-a"),
         "an identical write after a delete makes the block current again");
  store.DeleteBlock("z-owner-a", nlohmann::json{{"reason", "test"}});
  auto create = value;
  create["expected_version_id"] = "";
  Expect(store.WriteBlock(create).value("status", std::string{}) != "version_conflict" &&
             !store.ReadBlock("z-owner-a").contains("status"),
         "a create-only write after a delete is not a version conflict");
  Expect(store.WriteBlock(create).value("status", std::string{}) == "version_conflict",
         "a create-only write of a current block is a version conflict");
  std::cout << "ok: knowledge-store-owner-scope-isolation\n";
}

void ProtectedReadRoutesTest() {
  const TempStoreDirectory temp_store;
  const auto path = temp_store.StorePath();
  const std::string owner = "owner:" + std::string(64, 'c');
  const std::string subject = "external_subject:service:alice";
  const auto ids = [](const nlohmann::json& results) {
    std::set<std::string> found;
    for (const auto& item : results) found.insert(item.value("block_id", std::string{}));
    return found;
  };
  {
    naim::knowledge_runtime::KnowledgeStore store(path);
    store.Open();
    store.WriteBlock(nlohmann::json{{"block_id", "owned"}, {"knowledge_id", "owned"},
                                    {"plane_id", "plane-p"}, {"title", "owned"},
                                    {"body", "garnet lynx private"},
                                    {"scope_ids", nlohmann::json::array({owner})}});
    store.WriteBlock(nlohmann::json{{"block_id", "public"}, {"knowledge_id", "public"},
                                    {"plane_id", "plane-p"}, {"title", "public"},
                                    {"body", "garnet lynx public"}});
    store.WriteBlock(nlohmann::json{{"block_id", "subject-note"}, {"knowledge_id", "subject-note"},
                                    {"plane_id", "plane-p"}, {"body", "garnet subject note"},
                                    {"scope_ids", nlohmann::json::array({subject})}});
    store.WriteRelation(nlohmann::json{{"relation_id", "owned-edge"}, {"from_block_id", "owned"},
                                       {"to_block_id", "public"}, {"type", "related"},
                                       {"scope_ids", nlohmann::json::array({owner})}});
  }
  {
    // An old plane-wide index entry of the owner block.
    naim::knowledge_runtime::RocksDbJsonRepository repository(path);
    repository.Open();
    rocksdb::WriteBatch batch;
    repository.PutRetrieval(batch,
                            "p:" + naim::ComputeSha256Hex("plane-p") + ":t:" +
                                naim::ComputeSha256Hex("garnet") + ":owned",
                            nlohmann::json{{"block_id", "owned"}}.dump());
    repository.Write(batch, "simulate an old plane index entry");
  }
  naim::knowledge_runtime::KnowledgeStore store(path);
  store.Open();
  const nlohmann::json query{{"plane_id", "plane-p"}, {"query", "garnet"}, {"limit", 10}};
  Expect(ids(store.Search(query).at("results")) == std::set<std::string>{"public"},
         "an indexed owner block is not visible to a request without the owner");
  auto owned = query;
  owned["owner_scope"] = owner;
  Expect(ids(store.Search(owned).at("results")) == std::set<std::string>{"owned", "public"},
         "the owner finds its block");
  auto listing = nlohmann::json{{"plane_id", "plane-p"}, {"list_all", true}, {"limit", 10}};
  Expect(ids(store.Search(listing).at("results")) == std::set<std::string>{"public"},
         "a listing without the owner omits the owner block");
  listing["owner_scope"] = owner;
  Expect(ids(store.Search(listing).at("results")) == std::set<std::string>{"owned", "public"},
         "the owner listing has the owner block");
  const auto planeless =
      store.Search(nlohmann::json{{"list_all", true}, {"limit", 10}}).at("results").dump();
  Expect(planeless.find("\"owned\"") == std::string::npos &&
             planeless.find("subject-note") == std::string::npos,
         "a search without a plane does not show private blocks, also not as ids");
  auto selected = query;
  selected["selected_knowledge_ids"] = nlohmann::json::array({"owned"});
  Expect(!ids(store.Search(selected).at("results")).contains("owned"),
         "a selected owner block is not visible without the owner");
  selected["owner_scope"] = owner;
  Expect(ids(store.Search(selected).at("results")).contains("owned"),
         "a selected owner block is visible to the owner");

  // Graph reads and the context with the graph.
  const auto edges = [&](const nlohmann::json& access) {
    return store.Neighbors("owned", access).value("neighbors", nlohmann::json::array()).size();
  };
  Expect(edges(nlohmann::json::object()) == 0 &&
             edges(nlohmann::json{{"owner_scope", owner}}) == 1,
         "only the owner reads the neighbors of its block");
  Expect(store.GraphNeighborhood({{"center_id", "owned"}, {"plane_id", "plane-p"}})
                 .value("nodes", nlohmann::json::array())
                 .empty() &&
             !store.GraphNeighborhood({{"center_id", "owned"}, {"plane_id", "plane-p"},
                                       {"owner_scope", owner}})
                  .value("nodes", nlohmann::json::array())
                  .empty(),
         "only the owner reads the graph of its block");
  auto graph_context = owned;
  graph_context["include_graph"] = true;
  graph_context["max_graph_depth"] = 1;
  const auto context = store.Context(graph_context).at("context");
  Expect(ids(context).contains("owned") && ids(context).contains("public"),
         "the owner context with the graph includes the owner block");

  // By-id and listing routes: only admitted protected scopes.
  Expect(store.ReadBlock("owned", {}).contains("error") &&
             store.ReadBlock("subject-note", {owner}).contains("error") &&
             store.ReadBlock("owned", {owner}).contains("block") &&
             store.ReadBlock("public", {}).contains("block"),
         "a by-id read of a private block needs its admitted scope");
  Expect(store.ResolveHead("owned", {}).at("head").is_null() &&
             store.ResolveHead("owned", {owner}).at("head").is_object(),
         "a head read of a private block needs its admitted scope");
  Expect(store.Neighbors("owned", naim::knowledge_runtime::KnowledgeStore::AdmittedAccess({}))
                 .at("neighbors")
                 .empty() &&
             !store.Neighbors("owned",
                              naim::knowledge_runtime::KnowledgeStore::AdmittedAccess({owner}))
                  .at("neighbors")
                  .empty(),
         "a neighbors read of a private block needs its admitted scope");
  nlohmann::json untrusted{{"scope_ids", nlohmann::json::array({owner, "company", subject})},
                           {"scope_id", subject},
                           {"owner_scope", owner}};
  naim::knowledge_runtime::KnowledgeStore::RestrictProtectedScopes(untrusted);
  Expect(untrusted == nlohmann::json{{"scope_ids", nlohmann::json::array({"company"})}},
         "a read request keeps no protected scope that the controller did not admit");
  nlohmann::json trusted{{"scope_ids", nlohmann::json::array({subject})},
                         {"owner_scope", owner},
                         {naim::knowledge_runtime::KnowledgeStore::kAdmittedScopesField,
                          nlohmann::json::array({owner, subject})}};
  const auto before = trusted;
  naim::knowledge_runtime::KnowledgeStore::RestrictProtectedScopes(trusted);
  Expect(trusted == before, "admitted protected scopes stay");
  const auto exported = [&](const nlohmann::json& payload) {
    return store.MarkdownExport(payload).dump();
  };
  Expect(exported(nlohmann::json::object()).find("garnet lynx private") == std::string::npos &&
             exported({{"scope_ids", nlohmann::json::array({owner})}}).find(
                 "garnet lynx private") != std::string::npos,
         "a markdown export has a private block only for its scope");
  Expect(store.ClientSyncExport(nlohmann::json::object()).dump().find("garnet lynx private") ==
             std::string::npos,
         "an operator client sync export without the scope omits private blocks");
  store.CatalogUpsert({{"object_id", "owned"}, {"hints", nlohmann::json::array({"garnetcat"})},
                       {"scope_ids", nlohmann::json::array({owner})}});
  Expect(store.CatalogQuery({{"term", "garnetcat"}, {"plane_id", "plane-p"}})
                 .at("candidates")
                 .empty() &&
             !store.CatalogQuery({{"term", "garnetcat"}, {"plane_id", "plane-p"},
                                  {"scope_ids", nlohmann::json::array({owner})}})
                  .at("candidates")
                  .empty(),
         "a catalog read of a private object needs its scope");
  std::cout << "ok: knowledge-store-protected-read-routes\n";
}

// A vault can serve more than one plane. A record with no plane is shared: the
// client sync writes its shared records without one.
void PlaneClientSyncExportTest() {
  using nlohmann::json;
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
  store.Open();
  for (const auto& [id, plane] : std::vector<std::pair<std::string, std::string>>{
           {"a-own", "alpha"}, {"b-other", "beta"}, {"c-selected", "beta"}, {"d-shared", ""}}) {
    store.WriteBlock({{"block_id", id}, {"knowledge_id", "knowledge." + id},
                      {"owner_plane_id", plane}, {"title", id}, {"body", "record " + id}});
  }
  for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{
           {"a-own", "d-shared"}, {"a-own", "c-selected"}, {"a-own", "b-other"},
           {"b-other", "d-shared"}, {"a-own", "not-yet"}}) {
    store.WriteRelation({{"relation_id", from + "." + to}, {"from_block_id", from},
                         {"to_block_id", to}, {"type", "relates_to"}});
  }
  std::string pages;
  // Reads all pages, as a client does.
  const auto read = [&](json request) {
    std::pair<std::set<std::string>, std::set<std::string>> ids;
    request["limit"] = 1;
    for (bool blocks = true, relations = true; blocks || relations;) {
      request["include_blocks"] = blocks;
      request["include_relations"] = relations;
      const auto page = store.ClientSyncExport(request);
      pages += page.dump();
      for (const auto& block : page.at("blocks")) {
        ids.first.insert(block.at("block_id").get<std::string>());
      }
      for (const auto& relation : page.at("relations")) {
        ids.second.insert(relation.at("relation_id").get<std::string>());
      }
      blocks = !page.at("blocks_complete").get<bool>();
      relations = !page.at("relations_complete").get<bool>();
      request["block_start_after"] = page.at("block_next_cursor");
      request["relation_start_after"] = page.at("relation_next_cursor");
    }
    return ids;
  };
  const json plane{{"plane_only", true}, {"plane_id", "alpha"},
                   {"selected_knowledge_ids", json::array({"knowledge.c-selected"})}};
  const auto limited = read(plane);
  Expect(limited.first == std::set<std::string>{"a-own", "c-selected", "d-shared"},
         "an export of a plane has its records, its selected records and the shared records");
  Expect(limited.second ==
             std::set<std::string>{"a-own.c-selected", "a-own.d-shared", "a-own.not-yet"},
         "an export of a plane has no relation of a record of another plane");
  Expect(pages.find("b-other") == std::string::npos,
         "no page of an export of a plane, also no cursor, names a record of another plane");
  auto beta = plane;
  beta["plane_id"] = "beta";
  beta["block_start_after"] = store.ClientSyncExport({{"plane_only", true}, {"plane_id", "alpha"},
                                                      {"limit", 1}}).at("block_next_cursor");
  bool refused = false;
  try {
    store.ClientSyncExport(beta);
  } catch (const std::invalid_argument&) {
    refused = true;
  }
  Expect(refused, "a cursor of one plane must not be valid for another plane");
  store.DeleteBlock("b-other", {{"reason", "test"}});
  Expect(!read(plane).first.contains("b-other"),
         "an export of a plane has no deleted record of another plane");
  Expect(read({{"plane_only", true}}).first == std::set<std::string>{"d-shared"},
         "an export without the name of the plane has the shared records only");
  Expect(read({{"plane_id", "alpha"}, {"plane_only", "yes"}}).first.size() == 4,
         "an export of an administrator has all records");
  std::cout << "ok: knowledge-store-plane-client-sync-export\n";
}

void PlaneClientSyncPushTest() {
  using nlohmann::json;
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
  store.Open();
  const auto subject = "external_subject:" + std::string(64, 'a');
  const auto skill_owner = "owner:" + std::string(64, 'b');
  const auto add = [&](const std::string& id, const std::string& plane, json scopes,
                       const std::string& type) {
    store.WriteBlock({{"block_id", id}, {"knowledge_id", "knowledge." + id}, {"type", type},
                      {"owner_plane_id", plane}, {"title", id}, {"body", "CANARY " + id},
                      {"scope_ids", std::move(scopes)}});
  };
  for (const auto& [id, plane] : std::vector<std::pair<std::string, std::string>>{
           {"a-own", "alpha"}, {"a-old", "alpha"}, {"b-other", "beta"}, {"c-selected", "beta"},
           {"d-shared", ""}}) {
    add(id, plane, json::array(), "note");
  }
  add("subject-memory-1", "alpha", json::array({subject}), "subject_memory");
  add("skill-data-1", "alpha", json::array({skill_owner}), "skill_data");
  add("private-scope", "alpha", json::array({subject}), "note");
  // Two versions of one knowledge object, and ids with a colon.
  add("d-shared-linked", "", json::array(), "note");
  add("d-old", "", json::array(), "note");
  store.WriteBlock({{"block_id", "b-new"}, {"knowledge_id", "knowledge.d-old"},
                    {"owner_plane_id", "beta"}, {"title", "b-new"}, {"body", "CANARY b-new"}});
  add("device:b", "beta", json::array(), "note");
  add("a-private-link", "alpha", json::array(), "note");
  add("a-private-end", "alpha", json::array(), "note");
  add("b-deleted", "beta", json::array(), "note");
  store.DeleteBlock("b-deleted", {{"reason", "test"}});
  const auto relation = [](const std::string& from, const std::string& to) {
    return json{{"relation_id", from + "." + to}, {"from_block_id", from},
                {"to_block_id", to}, {"type", "relates_to"}};
  };
  for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{
           {"a-own", "d-shared"}, {"b-other", "a-own"}, {"c-selected", "d-shared"},
           {"d-shared", "b-other"}, {"b-other", "d-shared-linked"}, {"device:b", "d-shared"},
           {"private-scope", "a-private-end"}}) {
    store.WriteRelation(relation(from, to));
  }
  auto private_link = relation("a-private-link", "c-selected");
  private_link["scope_ids"] = json::array({subject});
  store.WriteRelation(private_link);
  const auto block = [](const std::string& id, json fields = json::object()) {
    json value{{"block_id", id}, {"knowledge_id", "knowledge." + id}, {"title", id},
               {"body", "changed"}};
    value.update(fields);
    return value;
  };
  const auto write = [](const std::string& type, const std::string& id, json payload,
                        const std::string& operation = "upsert",
                        const std::string& base_hash = "") {
    return json{{"outbox_id", operation + " " + id}, {"entity_type", type}, {"entity_id", id},
                {"operation", operation}, {"base_hash", base_hash},
                {"payload", std::move(payload)}};
  };
  const auto push = [&](json writes) {
    for (std::size_t index = 0; index < writes.size(); ++index) {
      writes[index]["outbox_id"] = "outbox-" + std::to_string(index);
    }
    return store.ClientSyncPush({{"plane_only", true}, {"plane_id", "alpha"},
                                 {"selected_knowledge_ids", json::array({"knowledge.c-selected"})},
                                 {"writes", std::move(writes)}});
  };
  const auto records = [&] {
    return store.ClientSyncExport(
        {{"limit", 1000}, {"scope_ids", json::array({subject, skill_owner})}});
  };
  const auto stored = [&](const std::string& id) {
    const auto page = records();
    for (const auto& item : page.at("blocks")) {
      if (item.at("block_id") == id) return item;
    }
    return json();
  };
  const auto relations = [&] {
    std::set<std::string> ids;
    const auto page = records();
    for (const auto& item : page.at("relations")) {
      ids.insert(item.at("relation_id").get<std::string>());
    }
    return ids;
  };

  // Each write is refused alone, in a batch with one open write.
  const std::string stale(64, '0');
  const json refused = json::array({
      write("kv_block", "b-other", block("b-other")),
      write("kv_block", "b-other", block("b-other"), "upsert", stale),
      write("kv_block", "b-other", json::object(), "delete"),
      write("kv_block", "c-selected", block("c-selected")),
      write("kv_block", "c-selected", block("c-selected"), "upsert", stale),
      write("kv_block", "c-selected", json::object(), "delete"),
      write("kv_block", "a-own", block("b-other")),
      write("kv_block", "a-own", block("a-own", {{"owner_plane_id", "beta"}})),
      write("kv_block", "a-own", block("a-own", {{"plane_id", "beta"}})),
      write("kv_block", "a-new", block("a-new", {{"owner_plane_id", "beta"}})),
      write("kv_block", "a-new", block("a-new", {{"knowledge_id", "knowledge.b-other"}})),
      write("kv_block", "a-new", block("a-new", {{"knowledge_id", "knowledge.private-scope"}})),
      write("kv_block", "a-new", block("a-new", {{"scope_ids", json::array({subject})}})),
      write("kv_block", "a-new", block("a-new", {{"type", "skill_data"}})),
      write("kv_block", "subject-memory-1", block("subject-memory-1")),
      write("kv_block", "subject-memory-1", block("subject-memory-1"), "upsert", stale),
      write("kv_block", "subject-memory-1", json::object(), "delete"),
      write("kv_block", "skill-data-1", block("skill-data-1"), "upsert", stale),
      write("kv_block", "skill-data-1", json::object(), "delete"),
      write("kv_block", "skill-data-new", block("skill-data-new")),
      write("kv_block", "private-scope", block("private-scope"), "upsert", stale),
      write("kv_block", "private-scope", json::object(), "delete"),
      write("kv_block", "", block("a-new")),
      write("kv_relation", "b-other.a-own", json::object(), "delete"),
      write("kv_relation", "c-selected.d-shared", json::object(), "delete"),
      write("kv_relation", "d-shared.b-other", json::object(), "delete"),
      write("kv_relation", "a-own.b-other", relation("a-own", "b-other")),
      write("kv_relation", "c-selected.a-own", relation("c-selected", "a-own")),
      write("kv_relation", "a-own.private-scope", relation("a-own", "private-scope")),
      write("kv_relation", "a-own.new", relation("a-own", "d-shared")),
      write("kv_block", "b-deleted", block("b-deleted")),
      write("kv_block", "d-shared-linked", json::object(), "delete"),
      write("kv_block", "a-private-link", json::object(), "delete"),
      write("kv_block", "a-private-end", json::object(), "delete"),
      write("kv_block", "a-new", block("a-new", {{"knowledge_id", "knowledge.d-old"}})),
      write("kv_block", "a-new", block("a-new", {{"scope_ids", json::array({"owner"})}})),
      // The key of the stored relation device:b - relates_to - d-shared.
      write("kv_relation", "d-shared:device:b.d-shared",
            {{"relation_id", "d-shared:device:b.d-shared"}, {"from_block_id", "device"},
             {"type", "b"}, {"to_block_id", "relates_to"}}),
      write("kv_block", "a-own", block("a-own", {{"owner_plane_id", nullptr}})),
      write("kv_block", "a-own", block("a-own", {{"knowledge_id", 5}})),
      write("kv_block", "a-own", {{"block_id", 5}}),
      write("kv_relation", "a-own.bad", {{"from_block_id", 5}, {"to_block_id", "a-own"}}),
      write("kv_block", "a-own", json::array()),
  });
  const auto before = records();
  for (const auto& item : refused) {
    const auto step = item.at("operation").get<std::string>() + " " +
                      item.at("payload").dump() + " as " + item.at("entity_id").dump();
    const auto answer = push(json::array(
        {item, write("kv_block", "a-missing", json::object(), "delete")}));
    Expect(answer.at("accepted_outbox_ids") == json::array({"outbox-1"}),
           "the other write of the batch must be accepted: " + step + ": " + answer.dump());
    Expect(answer.at("conflicts") ==
               json::array({{{"outbox_id", "outbox-0"}, {"entity_type", item.at("entity_type")},
                             {"entity_id", item.at("entity_id")},
                             {"operation", item.at("operation")}, {"reason", "write_refused"}}}),
           "a refused write must have the one answer without data: " + step);
    Expect(records() == before, "a refused write must change nothing: " + step);
  }
  Expect(store.ReadBlock("subject-memory-1", {subject}).at("block").at("body") ==
             "CANARY subject-memory-1",
         "a push of a plane must not change private owner data");

  // A delete of a block changes only its relations and its head.
  const auto deletes = push(json::array(
      {write("kv_block", "device", block("device")),
       write("kv_block", "device", json::object(), "delete"),
       write("kv_block", "d-old", json::object(), "delete")}));
  Expect(deletes.at("accepted_outbox_ids").size() == 3 &&
             relations().contains("device:b.d-shared") &&
             store.ResolveHead("knowledge.d-old").at("head").at("head_block_id") == "b-new",
         "a delete must keep the relations of other blocks and the head of another block");

  // The open writes, as a client sends them: a relation can be before its blocks.
  const json open = json::array({
      write("kv_relation", "a-new.a-later", relation("a-new", "a-later")),
      write("kv_block", "a-own", block("a-own")),
      write("kv_block", "a-old", block("a-old", {{"owner_plane_id", "alpha"}})),
      write("kv_block", "d-shared", block("d-shared", {{"owner_plane_id", "alpha"}})),
      write("kv_block", "a-new", block("a-new", {{"plane_id", "alpha"}})),
      write("kv_block", "d-new", block("d-new")),
      write("kv_relation", "a-own.c-selected", relation("a-own", "c-selected")),
      write("kv_relation", "a-own.d-shared", json::object(), "delete"),
  });
  const auto answer = push(open);
  Expect(answer.at("conflicts").empty() && answer.at("accepted_outbox_ids").size() == open.size(),
         "the writes of the plane and the shared writes must be accepted: " + answer.dump());
  for (const auto& [id, owner] : std::vector<std::pair<std::string, std::string>>{
           {"a-own", "alpha"}, {"a-old", "alpha"}, {"d-shared", ""}, {"a-new", "alpha"},
           {"d-new", ""}}) {
    const auto value = stored(id);
    Expect(value.at("body") == "changed" && value.value("owner_plane_id", "") == owner,
           "an accepted write must keep the owner plane: " + value.dump());
  }
  Expect(relations().contains("a-own.c-selected") && relations().contains("a-new.a-later") &&
             !relations().contains("a-own.d-shared"),
         "the relations of the plane must be written and deleted");
  Expect(push(json::array({write("kv_block", "a-own", json::object(), "delete")}))
                 .at("conflicts").empty() && !relations().contains("b-other.a-own"),
         "the plane must delete its block, also with a relation of another plane to it");
  push(json::array({write("kv_block", "a-own", block("a-own"))}));
  const auto conflict = push(json::array(
      {write("kv_block", "a-own", block("a-own"), "upsert", stale)})).at("conflicts").at(0);
  Expect(conflict.at("reason") == "remote_changed" &&
             conflict.at("remote_payload").at("block_id") == "a-own",
         "a conflict of a record of the plane has the stored record");
  Expect(push(json::array({write("kv_block", "a-old", json::object(), "delete"),
                           write("kv_block", "d-new", json::object(), "delete")}))
                 .at("accepted_outbox_ids").size() == 2,
         "the plane must delete its records and the shared records");

  // An administrator has all planes.
  Expect(store.ClientSyncPush({{"plane_id", "alpha"},
                               {"writes", json::array({write("kv_block", "b-other",
                                                             json::object(), "delete")})}})
                 .at("accepted_outbox_ids").size() == 1,
         "a push of an administrator must change each plane");
  std::cout << "ok: knowledge-store-plane-client-sync-push\n";
}

void PlaneRecordWriteTest() {
  using nlohmann::json;
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
  store.Open();
  const auto subject = "external_subject:" + std::string(64, 'a');
  const auto block = [](const std::string& id, const std::string& plane = "") {
    json value{{"block_id", id}, {"knowledge_id", "knowledge." + id}, {"title", id},
               {"body", "record " + id}};
    if (!plane.empty()) value["owner_plane_id"] = plane;
    return value;
  };
  const auto relation = [](const std::string& from, const std::string& to) {
    return json{{"relation_id", from + "." + to}, {"from_block_id", from},
                {"to_block_id", to}, {"type", "relates_to"}};
  };
  // The fields that the controller sets for an access key.
  const auto limited = [](json value = json::object()) {
    value["plane_only"] = true;
    value["plane_id"] = "alpha";
    value["selected_knowledge_ids"] = json::array({"knowledge.p-selected"});
    return value;
  };
  for (const auto& [id, plane] : std::vector<std::pair<std::string, std::string>>{
           {"p-own", "alpha"}, {"p-other", "beta"}, {"p-selected", "beta"}, {"p-shared", ""},
           {"p", ""}, {"p:other", "beta"}}) {
    store.WriteBlock(block(id, plane));
  }
  auto private_block = block("p-private", "alpha");
  private_block["scope_ids"] = json::array({subject});
  store.WriteBlock(private_block);
  store.WriteRelation(relation("p-other", "p-selected"));
  store.WriteRelation(relation("p:other", "p-selected"));
  store.WriteRelation(relation("p-selected", "p:other"));
  const auto source = store.IngestSource(
      {{"source_kind", "document"}, {"source_ref", "doc"}, {"content", "x"}});
  const auto source_block = source.at("source_block_id").get<std::string>();
  store.WriteRelation(relation("p-other", source_block));
  const auto records = [&] {
    const auto all =
        store.ClientSyncExport({{"limit", 1000}, {"scope_ids", json::array({subject})}});
    return json::array({all.at("blocks"), all.at("relations")});
  };
  const auto before = records();
  const auto unchanged = [&](const std::string& step) {
    Expect(records() == before, "a refused write must change nothing: " + step);
  };
  const auto refused = [&](const json& answer, const std::string& step) {
    Expect(answer == json{{"error", "write_refused"},
                          {"message", "the plane cannot change this record"}},
           "the write must be refused without data: " + step + ": " + answer.dump());
    unchanged(step);
  };
  // A proposal, its merge and the accept of its review item.
  int capsules = 0;
  const auto overlay = [&](const json& blocks, const json& relations, double confidence = 0.9) {
    return json{{"capsule_id", "capsule-" + std::to_string(++capsules)},
                {"confidence", confidence},
                {"proposed_blocks", blocks},
                {"proposed_relations", relations}};
  };
  const auto merge = [&](const json& proposal, const std::string& plane = "alpha") {
    return store.TriggerReplicaMerge(
        {{"plane_id", plane}, {"capsule_id", proposal.at("capsule_id")}});
  };
  const auto review_of = [&](const json& proposal) {
    const auto items = store.ListReviewItems({{"limit", 200}}).at("items");
    for (const auto& item : items) {
      if (item.at("conflicts").at(0).at("capsule_id") == proposal.at("capsule_id")) {
        return item.at("review_id").get<std::string>();
      }
    }
    throw std::runtime_error("the proposal must have a review item");
  };

  for (const std::string id : {"p-other", "p-selected", "p-private", "skill-data-1"}) {
    const auto proposal = overlay(json::array({block(id)}), json::array());
    store.WriteOverlay(limited(proposal));
    const auto result = merge(proposal);
    Expect(result.at("accepted") == 0 && result.at("review") == 1,
           "a merge must not write the proposed block " + id + ": " + result.dump());
    unchanged("merge " + id);

    const auto weak = overlay(json::array({block("p-new"), block(id)}), json::array(), 0.1);
    store.WriteOverlay(limited(weak));
    Expect(merge(weak).at("review") == 1, "a weak proposal must need a review");
    refused(store.DecideReviewItem(review_of(weak), limited({{"action", "accept"}})),
            "accept " + id);
  }
  // A proposal from a controller without the limit, merged by a limited caller.
  const auto earlier = overlay(json::array({block("p-other")}),
                               json::array({relation("p-own", "p-other")}));
  auto stored = earlier;
  stored["plane_id"] = "alpha";
  store.WriteOverlay(stored);
  const auto limited_merge =
      store.TriggerReplicaMerge(limited({{"capsule_id", earlier.at("capsule_id")}}));
  Expect(limited_merge.at("accepted") == 0 && limited_merge.at("review") == 1,
         "a limited merge must not write records of other planes: " + limited_merge.dump());
  unchanged("limited merge");
  // The two routes that merge the scheduled proposals of the plane.
  for (const bool daily : {false, true}) {
    auto scheduled = overlay(json::array({block("p-other")}), json::array());
    scheduled["plane_id"] = "alpha";
    store.WriteOverlay(scheduled);
    store.ScheduleReplicaMerge(
        {{"plane_id", "alpha"}, {"capsule_id", scheduled.at("capsule_id")}});
    daily ? store.ReconcileDailyReplicaSchedules(limited())
          : store.RunScheduledReplicaMerges(limited());
    review_of(scheduled);
    unchanged("scheduled merge");
  }
  auto foreign = overlay(json::array({block("p-new-beta", "beta")}), json::array(), 0.1);
  foreign["plane_id"] = "beta";
  store.WriteOverlay(foreign);
  merge(foreign, "beta");
  for (const std::string action : {"accept", "reject"}) {
    refused(store.DecideReviewItem(review_of(foreign), limited({{"action", action}})),
            action + " the review item of another plane");
  }
  const auto imported = store.MarkdownImport(limited(
      {{"capsule_id", "import"},
       {"files", json::array({{{"path", "a.md"},
                               {"content", "---\nknowledge_id: knowledge.p-other\n---\n# A"}}})}}));
  Expect(imported.at("accepted_for_review").size() == 1, "the import must make a proposal");
  store.TriggerReplicaMerge({{"plane_id", "alpha"}, {"capsule_id", "import"}});
  refused(store.DecideReviewItem(review_of({{"capsule_id", "import"}}),
                                 limited({{"action", "accept"}})),
          "accept an import for the head of another plane");

  for (const std::string id : {"p-other", "p-selected", "p-private"}) {
    refused(store.DeleteBlock(id, limited()), "delete " + id);
  }
  refused(store.DeleteSource(source_block, limited()), "delete a source with a foreign relation");
  refused(store.WriteRelation(limited(relation("p-own", "p-other"))), "relation");
  refused(store.WriteRelation(limited(relation("p-own", "p-private"))), "private relation");
  auto wrong_id = relation("p-own", "p-shared");
  wrong_id["relation_id"] = 1;
  refused(store.WriteRelation(limited(wrong_id)), "relation with a wrong id");
  refused(store.DeleteRelation("p-other.p-selected", limited()), "delete relation");

  // The selection of the caller counts, not the selection at the time of the proposal.
  const auto old_selection =
      overlay(json::array(), json::array({relation("p-own", "p-selected")}));
  store.WriteOverlay(limited(old_selection));
  auto new_selection = limited({{"capsule_id", old_selection.at("capsule_id")}});
  new_selection["selected_knowledge_ids"] = json::array();
  Expect(store.TriggerReplicaMerge(new_selection).at("review") == 1,
         "a merge must not use an old selection");
  unchanged("old selection");

  const auto good = overlay(json::array({block("p-own"), block("p-merged"), {{"title", "no id"}}}),
                            json::array({relation("p-own", "p-selected")}));
  store.WriteOverlay(limited(good));
  const auto merged = merge(good);
  Expect(merged.at("accepted") == 4 && merged.at("rejected") == 0 &&
             store.ReadBlock("p-own").at("block").at("owner_plane_id") == "alpha",
         "a merge must write the records of the plane: " + merged.dump());
  const auto weak = overlay(json::array({block("p-reviewed")}), json::array(), 0.1);
  store.WriteOverlay(limited(weak));
  merge(weak);
  Expect(store.DecideReviewItem(review_of(weak), limited({{"action", "accept"}})).at("status") ==
                 "accepted" &&
             store.ReadBlock("p-reviewed").contains("block"),
         "a key must accept a proposal for its plane");
  auto unnamed = relation("p-own", "p-shared");
  unnamed.erase("relation_id");
  Expect(store.WriteRelation(limited(unnamed)).contains("relation") &&
             store.DeleteRelation("p-own.p-selected", limited()).at("status") == "deleted" &&
             store.DeleteBlock("p-merged", limited()).at("status") == "deleted" &&
             store.DeleteBlock("p-missing", limited()).at("error") == "not_found",
         "a key must change the relations and delete the blocks of its plane");
  Expect(store.PurgeBlocks({{"block_ids", json::array({"p"})}}).at("purged").size() == 1 &&
             store.Neighbors("p:other").at("neighbors").size() == 2,
         "a purge must keep the relations of other blocks");

  // The purge of a prefix reads each page and keeps the closed blocks.
  std::string pages;
  auto request = limited({{"block_id_prefix", "p"}, {"limit", 1}});
  for (bool complete = false; !complete;) {
    const auto page = store.PurgeBlocksByPrefix(request);
    pages += page.dump();
    complete = page.at("complete").get<bool>();
    request["start_after"] = page.at("next_cursor");
  }
  Expect(pages.find("p-other") == std::string::npos && pages.find("p-private") == std::string::npos,
         "the purge of a prefix must not name a closed block: " + pages);
  for (const std::string id : {"p-own", "p-shared", "p-reviewed"}) {
    Expect(!store.ReadBlock(id).contains("block"), "a block of the plane must go: " + id);
  }
  for (const std::string id : {"p-other", "p-selected", "p-private", "p:other"}) {
    Expect(store.ReadBlock(id).contains("block"), "a closed block must stay: " + id);
  }
  const auto all = store.PurgeBlocksByPrefix({{"block_id_prefix", "p-"}, {"limit", 2}});
  Expect(all.at("processed") == 2 && all.at("purged") == 2 && all.at("next_cursor") == "p-private",
         "an administrator must purge each block: " + all.dump());
  Expect(store.DecideReviewItem(review_of(foreign), {{"action", "accept"}}).at("status") ==
                 "accepted" &&
             store.ReadBlock("p-new-beta").contains("block"),
         "an administrator must accept each proposal");
  // A merge of a limited caller does not lose a proposal of an administrator.
  // A limit field in a record has no effect.
  auto marked = relation("p-own", "p-new-beta");
  marked["plane_only"] = true;
  auto unlimited = overlay(json::array({block("p-new-beta")}), json::array({marked}));
  unlimited["plane_id"] = "alpha";
  store.WriteOverlay(unlimited);
  store.TriggerReplicaMerge(limited({{"capsule_id", unlimited.at("capsule_id")}}));
  Expect(store.DecideReviewItem(review_of(unlimited), {{"action", "accept"}}).at("status") ==
                 "accepted" &&
             store.DeleteRelation("p-own.p-new-beta", json::object()).at("status") == "deleted",
         "an administrator must accept the proposal after a limited merge");
  auto broken = block("p-broken");
  broken["text_index_mode"] = "x";
  auto failing = overlay(json::array({block("p-first"), broken}), json::array());
  failing["plane_id"] = "alpha";
  store.WriteOverlay(failing);
  const auto reviewed = merge(failing);
  Expect(reviewed.at("accepted") == 0 && reviewed.at("review") == 1 &&
             reviewed.at("checkpoint").at("status") == "completed" &&
             !store.ReadBlock("p-first").contains("block"),
         "an invalid overlay must go to review before any record is written: " + reviewed.dump());
  std::cout << "ok: knowledge-store-plane-record-write\n";
}

void InvalidOverlayDoesNotStopReplicaMergeTest() {
  using nlohmann::json;
  const TempStoreDirectory temp_store;
  const json merge{{"plane_id", "merge-test"}, {"capsule_id", "merge-test-capsule"}};
  const auto overlay = [&](const json& blocks, const json& relations) {
    auto proposal = merge;
    proposal["proposed_blocks"] = blocks;
    proposal["proposed_relations"] = relations;
    return proposal;
  };
  std::string invalid_id;
  {
    naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
    store.Open();
    store.WriteOverlay(overlay(json::array({{{"body", "firstoverlay"}}}), json::array()));
    const auto invalid = store.WriteOverlay(overlay(
        json::array({{{"block_id", "partial-overlay"}, {"body", "must not be written"}}}),
        json::array({{{"from_block_id", "partial-overlay"}}})));
    invalid_id = invalid.at("overlay_change_id").get<std::string>();
    const auto last = store.WriteOverlay(overlay(
        json::array({{{"block_id", "last-overlay"}, {"body", "lastoverlay"}}}), json::array()));
    const auto first_merge = store.TriggerReplicaMerge(merge);
    Expect(first_merge.at("status") == "completed" && first_merge.at("accepted") == 2 &&
               first_merge.at("review") == 1 &&
               first_merge.at("checkpoint").at("overlay_event_seq_to") == last.at("overlay_event_seq"),
           "merge must finish after queuing the invalid overlay");
    Expect(store.ReadBlock("last-overlay").contains("block") &&
               !store.ReadBlock("partial-overlay").contains("block"),
           "a later overlay must apply and the invalid overlay must not write partial data");
  }
  {
    naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
    store.Open();
    const auto retry = store.TriggerReplicaMerge(merge);
    const auto review_items = store.ListReviewItems(json::object()).at("items");
    Expect(retry.at("accepted") == 0 && retry.at("review") == 0 && review_items.size() == 1 &&
               review_items.front().at("overlay_change_id") == invalid_id &&
               review_items.front().at("type") == "invalid_overlay" &&
               store.Search({{"query", "firstoverlay"}}).at("results").size() == 1,
           "retry after reopening must not add copies of applied records or review items");
  }
}

void PrivateRecordWriteTest() {
  using nlohmann::json;
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
  store.Open();
  const auto subject = "external_subject:" + std::string(64, 'a');
  const auto block = [](const std::string& id, const std::string& knowledge, const json& more) {
    json value{{"block_id", id}, {"knowledge_id", knowledge}, {"title", id}, {"body", "x " + id}};
    value.update(more);
    return value;
  };
  // The field that the controller sets for a caller that is not an administrator.
  const auto closed = [](json value) {
    value["private_closed"] = true;
    return value;
  };
  store.WriteBlock(block("scoped", "k-scoped", {{"scope_ids", json::array({subject})}}));
  store.WriteBlock(block("owned", "k-owned", {{"scope_ids", json::array({"owner:one"})}}));
  store.WriteBlock(block("memory", "k-memory", {{"type", "subject_memory"}}));
  store.WriteBlock(block("skill", "k-skill", {{"type", "skill_data"}}));
  store.WriteBlock(block("pool", "k-pool", {{"owner_plane_id", "beta"}}));
  store.WriteBlock(block("older", "k-mixed", json::object()));
  store.WriteBlock(block("newer", "k-mixed", {{"scope_ids", json::array({subject})}}));

  const auto refused = [&](const json& answer, const std::string& step) {
    Expect(answer == json{{"error", "write_refused"},
                          {"message", "the plane cannot change this record"}},
           "the write must be refused without data: " + step + ": " + answer.dump());
  };
  const auto before = store.Status("test").at("latest_event_sequence");
  for (const std::string id : {"scoped", "owned", "memory", "skill"}) {
    refused(store.WriteBlock(closed(block(id, "k-" + id, {{"body", "new"}}))), "replace " + id);
    refused(store.WriteBlock(closed(block(id, "k-" + id, {{"expected_version_id", "wrong"}}))),
            "read the version of " + id);
    refused(store.WriteBlock(closed(block("new", "k-" + id, json::object()))),
            "move the head of " + id);
    refused(store.PurgeBlocks(closed({{"block_ids", json::array({id})}})), "purge " + id);
    refused(store.PurgeBlocks(closed({{"block_ids", json::array({"pool", id})}})),
            "purge a batch with " + id);
    refused(store.UpdateHead("k-" + id, closed({{"head_block_id", id}})), "head of " + id);
  }
  // A private record in place of an open block would close it for each caller.
  for (const json& mark : {json{{"type", "subject_memory"}}, json{{"type", "skill_data"}},
                           json{{"scope_ids", json::array({"owner"})}}}) {
    refused(store.WriteBlock(closed(block("pool", "k-pool", mark))), "close " + mark.dump());
  }
  refused(store.UpdateHead("k-mixed", closed({{"head_block_id", "older"}})),
          "move a private head to an open block");
  refused(store.PurgeBlocks(closed({{"block_ids", json::array({"subject-memory-none"})}})),
          "purge a private id without a block");
  Expect(store.Status("test").at("latest_event_sequence") == before &&
             store.ReadBlock("pool").contains("block"),
         "a refused write must change nothing");

  // The planes of one pool replace and purge the blocks of each other.
  const auto replaced = store.WriteBlock(
      closed(block("pool", "k-pool", {{"owner_plane_id", "alpha"}, {"body", "next"}})));
  Expect(replaced.at("block").at("owner_plane_id") == "alpha" &&
             !replaced.at("block").contains("private_closed"),
         "a block of another plane must stay open: " + replaced.dump());
  Expect(store.WriteBlock(closed({{"title", "no id"}})).contains("block") &&
             store.UpdateHead("k-pool", closed({{"head_block_id", "pool"}})).contains("head"),
         "a new block and an open head must stay open");
  const auto purged =
      store.PurgeBlocks(closed({{"block_ids", json::array({"missing", "older", "pool"})}}));
  Expect(purged.at("purged").size() == 2 && purged.at("already_absent").size() == 1,
         "a purge of open blocks must work: " + purged.dump());

  // An administrator has no limit, and a limit field in a stored proposal has no effect.
  store.WriteOverlay({{"plane_id", "alpha"}, {"capsule_id", "c"}, {"confidence", 0.9},
                      {"proposed_blocks",
                       json::array({closed(block("scoped", "k-scoped", {{"body", "merged"}}))})}});
  Expect(store.TriggerReplicaMerge({{"plane_id", "alpha"}, {"capsule_id", "c"}})
                 .at("accepted") == 1 &&
             store.WriteBlock(block("owned", "k-owned", {{"body", "new"}})).contains("block") &&
             store.PurgeBlocks({{"block_ids", json::array({"memory", "skill", "scoped"})}})
                     .at("purged").size() == 3,
         "an administrator must change each record");
  std::cout << "ok: knowledge-store-private-record-write\n";
}

void OwnerCandidateBudgetTest() {
  const TempStoreDirectory temp_store;
  naim::knowledge_runtime::KnowledgeStore store(temp_store.StorePath());
  store.Open();
  const std::string owner = "owner:" + std::string(64, 'd');
  std::string query;
  // 16 terms with 40 distinct owner keys each: more than the shared limit.
  for (int term = 0; term < 16; ++term) {
    const auto word = "longownerterm" + std::string(1, static_cast<char>('a' + term));
    query += word + " ";
    for (int key = 0; key < 40; ++key) {
      const auto id = "owner-" + std::to_string(term) + "-" + std::to_string(key);
      store.WriteBlock(nlohmann::json{{"block_id", id}, {"knowledge_id", id},
                                      {"plane_id", "plane-b"}, {"body", word},
                                      {"scope_ids", nlohmann::json::array({owner})}});
    }
  }
  store.WriteBlock(nlohmann::json{{"block_id", "a-plane"}, {"knowledge_id", "a-plane"},
                                  {"plane_id", "plane-b"},
                                  {"body", "zebrafact longownertermp"}});
  const auto results = store.Search(nlohmann::json{{"plane_id", "plane-b"},
                                                   {"query", query + "zebrafact"},
                                                   {"owner_scope", owner},
                                                   {"limit", 100}})
                           .at("results");
  Expect(std::any_of(results.begin(), results.end(),
                     [](const nlohmann::json& item) {
                       return item.value("block_id", std::string{}) == "a-plane";
                     }),
         "many owner keys do not take the candidates of the plane knowledge");
  std::cout << "ok: knowledge-store-owner-candidate-budget\n";
}

void ReadOnlyArchiveTest() {
  const TempStoreDirectory temp_store;
  const auto path = temp_store.StorePath();
  const nlohmann::json block{{"block_id", "archive-test-block"},
                             {"knowledge_id", "archive-test-knowledge"},
                             {"plane_id", "plane-test"},
                             {"type", "note"},
                             {"title", "Archive test"},
                             {"body", "preserved archive record"},
                             {"scope_ids", nlohmann::json::array({"owner-test"})}};
  {
    naim::knowledge_runtime::KnowledgeStore writable(path);
    writable.Open();
    writable.WriteBlock(block);
  }
  naim::knowledge_runtime::KnowledgeStore archive(path, false, true);
  archive.Open();
  const auto before = archive.Status("kv-archive-test");
  Expect(before.value("read_only", false) &&
             before.value("store_profile", "") == "archive-read-only" &&
             archive.ReadBlockForUsing("archive-test-block").contains("block"),
         "read-only archive must expose existing records without migration");
  bool rejected = false;
  try {
    auto changed_block = block;
    changed_block["body"] = "this write must fail";
    archive.WriteBlock(changed_block);
  } catch (const std::runtime_error& error) {
    rejected = std::string(error.what()).find("read-only") != std::string::npos;
  }
  Expect(rejected && archive.Status("kv-archive-test").value("latest_event_sequence", 0) ==
                         before.value("latest_event_sequence", 0),
         "read-only archive must reject writes without advancing its event chain");
}

void GraphReadTest() {
  const TempStoreDirectory directory;
  naim::knowledge_runtime::KnowledgeStore store(directory.StorePath());
  store.Open();
  const auto write = [&](const std::string& id, const std::string& scope = "team") {
    return store.WriteBlock({{"block_id", id}, {"knowledge_id", id}, {"plane_id", "graph-plane"},
      {"type", "note"}, {"title", id}, {"body", "private body"},
      {"scope_ids", nlohmann::json::array({scope})},
      {"payload", {{"tags", nlohmann::json::array({"graph"})}}}});
  };
  write("a"); write("b"); write("c"); write("secret", "external_subject:someone");
  const auto relation = [&](const std::string& id, const std::string& from, const std::string& to) {
    store.WriteRelation({{"relation_id", id}, {"from_block_id", from}, {"to_block_id", to},
                         {"type", "depends_on"}, {"scope_ids", nlohmann::json::array({"team"})}});
  };
  relation("ab", "a", "b"); relation("bc", "b", "c"); relation("aa", "a", "a");
  relation("ab-second", "a", "b"); relation("hidden", "a", "secret");
  nlohmann::json query{{"center_id", "a"}, {"depth", 0}, {"plane_id", "graph-plane"},
                       {"scope_ids", nlohmann::json::array({"team"})}};
  auto result = store.GraphNeighborhood(query);
  Expect(result.at("nodes").size() == 1, "zero-hop graph must return only its center");
  Expect(result.at("nodes").at(0).at("degree") == 3, "degree counts distinct visible relations and a self-loop once");
  Expect(!result.at("nodes").at(0).contains("body"), "graph metadata must omit record bodies");
  query["depth"] = 1;
  result = store.GraphNeighborhood(query);
  Expect(result.at("nodes").size() == 2 && result.at("edges").size() == 3,
         "one-hop graph must contain both endpoints and distinct parallel relations");
  Expect(result.dump().find("secret") == std::string::npos, "hidden endpoints and identifiers must not leak");
  query["center_id"] = "b"; query["direction"] = "outgoing";
  result = store.GraphNeighborhood(query);
  Expect(result.at("nodes").size() == 2 && result.at("edges").size() == 1,
         "outgoing traversal must exclude incoming neighbors");
  query.erase("center_id"); query.erase("direction"); query["max_nodes"] = 1;
  auto page = store.GraphOverview(query);
  Expect(page.at("nodes").size() == 1 && page.at("partial") == true && !page.at("next_cursor").get<std::string>().empty(),
         "bounded overview must report partial data and a continuation cursor");
  query["cursor"] = page.at("next_cursor");
  const auto next = store.GraphOverview(query);
  Expect(next.at("nodes").at(0).at("id") != page.at("nodes").at(0).at("id"), "cursor must advance the overview");
  auto changed_scope = query; changed_scope["plane_id"] = "other";
  bool denied = false;
  try { store.GraphOverview(changed_scope); } catch (const std::invalid_argument&) { denied = true; }
  Expect(denied, "cursor must be bound to the graph authorization and filter context");
  auto last_page = next;
  for (int page_index = 0; page_index < 10 && !last_page.value("next_cursor", "").empty(); ++page_index) {
    query["cursor"] = last_page.at("next_cursor");
    last_page = store.GraphOverview(query);
  }
  Expect(last_page.at("partial") == true && last_page.value("next_cursor", "").empty(),
         "a continuation page must not claim a complete graph when previous page endpoints are absent");
  write("d");
  Expect(store.GraphOverview(query).value("status", "") == "snapshot_changed", "writes must invalidate old graph cursors");
  store.WriteBlock({{"block_id", "a-new-head"}, {"knowledge_id", "a"}, {"plane_id", "graph-plane"},
    {"title", "New head"}, {"body", "New content"}, {"scope_ids", nlohmann::json::array({"team"})}});
  result = store.GraphOverview({{"plane_id", "graph-plane"}, {"scope_ids", nlohmann::json::array({"team"})}});
  bool historical_endpoint = false;
  for (const auto& node : result.at("nodes"))
    historical_endpoint |= node.at("block_id") == "a" && node.at("version_state") == "historical";
  Expect(historical_endpoint && result.at("edges").size() == 4,
         "overview must retain historical relation endpoints without moving their links to the new head");
}

// The structure scan of the office reflection: the visible heads of a plane
// in pages, with their relations and catalog flag, and no body.
void StructureScanTest() {
  const TempStoreDirectory directory;
  naim::knowledge_runtime::KnowledgeStore store(directory.StorePath());
  store.Open();
  const auto write = [&](const std::string& id, const std::string& plane) {
    store.WriteBlock({{"block_id", id}, {"knowledge_id", id}, {"plane_id", plane},
                      {"type", "note"}, {"title", "Title " + id},
                      {"body", "Unique body text " + id + " of the scan test."}});
  };
  write("scan-a", "scan-plane");
  write("scan-b", "scan-plane");
  write("scan-c", "scan-plane");
  write("scan-other", "other-plane");
  store.WriteRelation({{"relation_id", "scan-ab"}, {"from_block_id", "scan-a"},
                       {"to_block_id", "scan-b"}, {"type", "related"}});
  store.CatalogUpsert({{"object_id", "scan-object"}, {"knowledge_id", "scan-b"},
                       {"hints", nlohmann::json::array({"scan hint"})}});

  std::map<std::string, nlohmann::json> seen;
  nlohmann::json query{{"plane_id", "scan-plane"}, {"limit", 2}};
  int pages = 0;
  for (;;) {
    const auto page = store.StructureScan(query);
    ++pages;
    Expect(page.at("items").size() <= 2, "a structure scan page exceeds its limit");
    for (const auto& item : page.at("items")) {
      Expect(!item.contains("body"), "a structure scan must not return bodies");
      seen[item.at("block_id").get<std::string>()] = item;
    }
    if (page.at("done") == true) {
      Expect(page.at("next") == "", "the last structure scan page has a cursor");
      break;
    }
    Expect(pages < 5, "the structure scan does not end");
    query["after"] = page.at("next");
  }
  Expect(seen.size() == 3 && !seen.contains("scan-other") && pages >= 2,
         "the structure scan must page over the blocks of the plane only");
  Expect(seen.at("scan-a").at("relations").get<int>() >= 1 &&
             seen.at("scan-b").at("relations").get<int>() >= 1,
         "the structure scan must count stored relations");
  Expect(seen.at("scan-b").at("cataloged") == true && seen.at("scan-a").at("cataloged") == false,
         "the structure scan must find the catalog entry of a knowledge id");

  // A catalog object that moves to another knowledge id leaves the first one,
  // and its new hints replace the old terms.
  store.CatalogUpsert({{"object_id", "scan-object"}, {"knowledge_id", "scan-c"},
                       {"hints", nlohmann::json::array({"moved hint"})}});
  Expect(store.CatalogQuery({{"term", "scan hint"}}).dump().find("scan-object") ==
                 std::string::npos &&
             store.CatalogQuery({{"term", "moved hint"}}).dump().find("scan-object") !=
                 std::string::npos,
         "a new version of a catalog object must replace its terms");
  // A knowledge id with the first one as its prefix does not catalog it.
  store.CatalogUpsert({{"object_id", "scan-prefix"}, {"knowledge_id", "scan-a:other"},
                       {"hints", nlohmann::json::array({"prefix hint"})}});
  std::map<std::string, bool> cataloged;
  const auto moved = store.StructureScan({{"plane_id", "scan-plane"}, {"limit", 10}});
  for (const auto& item : moved.at("items")) {
    cataloged[item.at("block_id").get<std::string>()] = item.at("cataloged").get<bool>();
  }
  Expect(!cataloged.at("scan-b") && cataloged.at("scan-c") && !cataloged.at("scan-a"),
         "a moved catalog object must leave its former knowledge id");

  bool refused = false;
  try {
    store.StructureScan({{"plane_id", "scan-plane"}, {"after", "blocks:scan-a"}});
  } catch (const std::invalid_argument&) {
    refused = true;
  }
  Expect(refused, "a structure scan cursor outside the heads must be refused");
}

void WaitForIndexLinks(naim::knowledge_runtime::KnowledgeStore &store) {
  for (int retry = 0; retry < 1000; ++retry) {
    const auto status = store.Status("fixture").at("index_links").at("state");
    if (status == "ready")
      return;
    Expect(status != "failed", "index link build failed");
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  throw std::runtime_error("index link build timed out");
}

void IndexLinksTest() {
  using json = nlohmann::json;
  const TempStoreDirectory directory;
  const auto path = directory.StorePath();
  json access{{"plane_id", "index-plane"},
              {"scope_ids", json::array({"team"})}};
  json source{
      {"block_id", "index"},       {"knowledge_id", "index-logical"},
      {"plane_id", "index-plane"}, {"title", "Navigation zirconium"},
      {"body", "Declared index"},  {"scope_ids", json::array({"team"})}};
  json links = json::array();
  std::string stable_id;
  long long sequence = 0;
  {
    naim::knowledge_runtime::KnowledgeStore store(path);
    store.Open();
    for (int i = 0; i < 50; ++i) {
      const auto id = "target-" + std::to_string(i);
      store.WriteBlock({{"block_id", id},
                        {"knowledge_id", "logical-" + id},
                        {"plane_id", "index-plane"},
                        {"title", "Evidence " + std::to_string(i)},
                        {"body", "Target body"},
                        {"scope_ids", json::array({"team"})}});
      links.push_back({{"knowledge_id", "logical-" + id}, {"block_id", id}});
    }
    links.push_back(links.at(0)); // repeated declaration is one edge
    links.push_back({{"knowledge_id", "missing"}});
    links.push_back(
        {{"knowledge_id", "logical-target-1"}, {"block_id", "target-2"}});
    links.push_back({{"title", "text-only reference is not a link"}});
    links.push_back(nullptr);
    source["payload"] = {{"links", links}};
    store.WriteBlock(source);
    WaitForIndexLinks(store);
    const auto graph = store.GraphOverview(access);
    Expect(graph.at("nodes").size() == 51 && graph.at("edges").size() == 50 &&
               !graph.at("partial").get<bool>(),
           "50 valid declarations must produce 50 complete index links");
    for (const auto &edge : graph.at("edges"))
      Expect(edge.at("origin") == "index_payload" &&
                 edge.at("type") == "index_entry" &&
                 edge.at("directed") == true,
             "projected links must retain their distinct provenance");
    auto metadata_update = source;
    metadata_update["payload"]["links"] =
        json::array({{{"knowledge_id", "logical-target-0"}}});
    store.WriteBlock(metadata_update);
    Expect(store.Neighbors("index", access).at("neighbors").size() == 1,
           "payload-only changes must update derived links even with the same "
           "body hash");
    store.WriteBlock(source);
    auto neighbors = store.Neighbors("index", access).at("neighbors");
    Expect(neighbors.size() == 50,
           "navigation must use the same index links as the graph");
    for (const auto &edge : neighbors)
      if (edge.at("to_block_id") == "target-0")
        stable_id = edge.at("relation_id");
    store.WriteBlock({{"block_id", "target-0-v2"},
                      {"knowledge_id", "logical-target-0"},
                      {"plane_id", "index-plane"},
                      {"title", "Current evidence"},
                      {"body", "New target"},
                      {"scope_ids", json::array({"team"})}});
    neighbors = store.Neighbors("index", access).at("neighbors");
    bool resolved = false;
    for (const auto &edge : neighbors)
      if (edge.at("relation_id") == stable_id)
        resolved = edge.at("to_block_id") == "target-0-v2";
    Expect(resolved,
           "logical links must follow current heads without changing identity");
    Expect(store.Neighbors("target-0", access).at("neighbors").empty(),
           "logical reverse links must leave historical versions");
    auto route_access = access;
    route_access["query"] = "zirconium";
    Expect(!store.QueryRoute(route_access).at("shard_requests").empty(),
           "index metadata must provide local route candidates");
    store.CatalogUpsert({{"object_id", "index"},
                         {"hints", json::array({"zirconium"})},
                         {"shard_id", "manual-shard"},
                         {"custom_metadata", "preserved"}});
    const auto catalog =
        store.CatalogQuery({{"term", "zirconium"},
                            {"plane_id", "index-plane"},
                            {"scope_ids", json::array({"team"})}});
    int copies = 0;
    for (const auto &item : catalog.at("candidates"))
      if (item.at("object_id") == "index") {
        ++copies;
        Expect(item.at("shard_id") == "manual-shard" &&
                   !item.contains("custom_metadata"),
               "manual routing metadata must take precedence");
      }
    Expect(copies == 1, "routing candidates must be unique");
    sequence = store.Status("fixture").at("latest_event_sequence");
  }
  // Simulate a pre-upgrade store. Rebuild secondary state, never canonical
  // events.
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(path);
    repository.Open();
    Expect(repository.GetJson("catalog_objects:index")->at("custom_metadata") ==
               "preserved",
           "derived routing must not change manual catalog metadata");
    rocksdb::WriteBatch batch;
    repository.DeleteIndex(batch, "meta:index_links");
    repository.Write(batch, "fixture remove index build metadata");
  }
  {
    naim::knowledge_runtime::KnowledgeStore store(path);
    store.Open();
    WaitForIndexLinks(store);
    Expect(store.Status("fixture").at("latest_event_sequence") == sequence,
           "backfill must not change canonical history");
    Expect(store.GraphOverview(access).at("edges").size() == 50,
           "existing declared links must be backfilled after restart");
    source["block_id"] = "index-v2";
    source["version_id"] = "v2";
    source["payload"]["links"] = json::array({{{"block_id", "target-0"}}});
    store.WriteBlock(source);
    Expect(store.Neighbors("index", access).at("neighbors").empty(),
           "old source versions must lose projected outgoing links");
    const auto pinned = store.Neighbors("index-v2", access).at("neighbors");
    Expect(pinned.size() == 1 && pinned.at(0).at("to_block_id") == "target-0",
           "block-only selectors must remain pinned");
    store.DeleteBlock("index-v2", json::object());
    Expect(store.Neighbors("target-0", access).at("neighbors").empty(),
           "source deletion must remove reverse navigation");
    store.UpdateHead("index-logical", {{"head_block_id", "index"}});
    Expect(store.Neighbors("index", access).at("neighbors").size() == 50,
           "explicit head rollback must restore source links");
    sequence = store.Status("fixture").at("latest_event_sequence");
  }
  {
    naim::knowledge_runtime::KnowledgeStore archive(
        path, false, true, path.parent_path() / "derived");
    archive.Open();
    WaitForIndexLinks(archive);
    Expect(archive.GraphOverview(access).at("edges").size() == 50,
           "read-only archives must use the external derived cache");
    Expect(archive.Status("fixture").at("latest_event_sequence") == sequence,
           "archive cache build must not write canonical history");
  }
}

void IndexLinksResumeTest() {
  using json = nlohmann::json;
  const TempStoreDirectory directory;
  const auto path = directory.StorePath();
  {
    naim::knowledge_runtime::KnowledgeStore store(path);
    store.Open();
    store.WriteBlock({{"block_id", "target"},
                      {"knowledge_id", "target"},
                      {"title", "Target"}});
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(path);
    repository.Open();
    rocksdb::WriteBatch batch;
    for (int i = 0; i < 900; ++i) {
      const auto id = "source-" + std::to_string(1000 + i);
      batch.Put("blocks:" + id,
                json{{"block_id", id},
                     {"knowledge_id", id},
                     {"payload",
                      {{"links", json::array({{{"knowledge_id", "target"}}})}}}}
                    .dump());
      batch.Put("heads:" + id, json{{"head_block_id", id}}.dump());
    }
    repository.DeleteIndex(batch, "meta:index_links");
    repository.Write(batch, "fixture pre-upgrade heads");
    std::recursive_mutex mutation;
    {
      naim::knowledge_runtime::KnowledgeIndexLinks index(repository, mutation,
                                                         false, {});
      index.Start();
      // Stop the builder after its first bounded synchronous page. A concurrent
      // page may finish before stop; both states must be safe to reopen.
    }
    const auto metadata =
        repository.CreateReadView()->GetIndexJson("meta:index_links").value();
    Expect(metadata.value("scanned_heads", 0) >= 256,
           "backfill must persist a bounded-page checkpoint");
  }
  {
    naim::knowledge_runtime::KnowledgeStore store(path);
    store.Open();
    WaitForIndexLinks(store);
    const auto graph = store.GraphOverview(json::object());
    Expect(graph.at("edges").size() == 900 && !graph.at("partial").get<bool>(),
           "resumed backfill must publish every source exactly once");
    Expect(store.Status("fixture").at("latest_event_sequence") == 2,
           "resumed derived work must leave the event chain unchanged");
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(path);
    repository.Open();
    std::recursive_mutex mutation;
    naim::knowledge_runtime::KnowledgeIndexLinks index(repository, mutation,
                                                       false, {});
    index.Start();
    const auto view = repository.CreateReadView();
    naim::knowledge_runtime::KnowledgeIndexLinks::View projection(index, *view);
    std::size_t budget = 14;
    bool complete = true;
    const auto edges = projection.Neighbors(
        view->GetJson("blocks:target").value(), budget, complete);
    Expect(edges.size() <= 2 && !complete,
           "high-degree reverse navigation must stop at its read budget");
  }
  {
    // A cache in canonical data is invalid. Failure must be explicit and must
    // not turn an archive into a writable store.
    naim::knowledge_runtime::KnowledgeStore archive(path, false, true,
                                                    path / "derived");
    archive.Open();
    Expect(archive.Status("fixture").at("index_links").at("state") ==
                   "failed" &&
               archive.GraphOverview(json::object()).at("partial") == true,
           "archive cache failure must produce partial graph diagnostics");
  }
  {
    const auto corrupt_cache = path.parent_path() / "corrupt-cache";
    std::filesystem::create_directories(corrupt_cache);
    std::ofstream(corrupt_cache / "CURRENT") << "missing-manifest\n";
    naim::knowledge_runtime::KnowledgeStore archive(path, false, true,
                                                    corrupt_cache);
    archive.Open();
    Expect(archive.Status("fixture").at("index_links").at("state") == "failed",
           "an unreadable cache must fail without dereferencing an unopened "
           "database");
  }
  {
    const auto corrupt_cache = path.parent_path() / "corrupt-metadata";
    {
      naim::knowledge_runtime::RocksDbJsonRepository repository(corrupt_cache);
      repository.Open();
      rocksdb::WriteBatch batch;
      repository.PutIndex(batch, "meta:index_links", json::array({"invalid"}));
      repository.Write(batch, "fixture invalid cache metadata");
    }
    naim::knowledge_runtime::KnowledgeStore archive(path, false, true,
                                                    corrupt_cache);
    archive.Open();
    Expect(archive.Status("fixture").at("index_links").at("state") ==
                   "failed" &&
               archive.GraphOverview(json::object()).at("partial") == true,
           "invalid cache metadata must not stop canonical archive reads");
  }
}

void IndexLinksPrivacyContextTest() {
  using json = nlohmann::json;
  const TempStoreDirectory directory;
  naim::knowledge_runtime::KnowledgeStore store(directory.StorePath());
  store.Open();
  const auto write = [&](const std::string &id, const std::string &plane,
                         const std::string &scope,
                         const json &payload = json::object()) {
    return store.WriteBlock(
        {{"block_id", id},
         {"knowledge_id", id},
         {"plane_id", plane},
         {"title", id},
         {"body", id == "start" ? "quartz anchor" : "Связанное доказательство"},
         {"scope_ids", json::array({scope})},
         {"payload", payload}});
  };
  write("visible", "owner", "team",
        {{"links", json::array({{{"knowledge_id", "start"}}})}});
  write("secret", "owner", "external_subject:other");
  write("private", "owner", "team", {{"visibility", "private"}});
  write("foreign", "other-plane", "team");
  write("start", "owner", "team",
        {{"links", json::array({{{"knowledge_id", "visible"}},
                                {{"knowledge_id", "secret"}},
                                {{"knowledge_id", "foreign"}}})}});
  json access{{"plane_id", "owner"}, {"scope_ids", json::array({"team"})}};
  const auto graph = store.GraphOverview(access);
  Expect(graph.at("edges").size() == 2 &&
             graph.dump().find("secret") == std::string::npos &&
             graph.dump().find("foreign") == std::string::npos,
         "links must not grant scope or plane access");
  auto unicode_route = access;
  unicode_route["query"] = "Связанное";
  Expect(!store.QueryRoute(unicode_route).at("shard_requests").empty(),
         "index routing must retain Unicode search terms");
  auto selected = access;
  selected["selected_knowledge_ids"] = json::array({"foreign"});
  Expect(store.GraphOverview(selected).at("edges").size() == 3,
         "explicit authorized selection may enable a cross-plane endpoint");
  Expect(store.GraphOverview(json::object()).dump().find("private") ==
             std::string::npos,
         "unscoped graph reads must omit private metadata");
  auto query = access;
  query["query"] = "quartz";
  query["token_budget"] = 3000;
  query["max_graph_depth"] = 4;
  const auto context = store.Context(query).at("context");
  Expect(context.size() == 2 && context.at(0).at("block_id") == "start" &&
             context.at(1).at("block_id") == "visible",
         "context must keep direct hits first and include unique linked "
         "evidence despite cycles");
  auto small_graph_context = query;
  small_graph_context["token_budget"] = 130;
  const auto compact = store.Context(small_graph_context).at("context");
  Expect(!compact.empty() && compact.at(0).at("block_id") == "start" &&
             naim::knowledge::EstimateContextTokens(compact) <= 130,
         "navigation metadata must not displace the first direct hit in a "
         "small budget");
  query["include_graph"] = false;
  Expect(store.Context(query).at("context").size() == 1,
         "graph expansion must honor include_graph=false");
  for (int budget : {1, 90, 130, 220}) {
    query["token_budget"] = budget;
    const auto response = store.Context(query);
    Expect(naim::knowledge::EstimateContextTokens(response.at("context")) <=
               budget,
           "every context entry, including the first, must share one token "
           "budget");
    (void)response.dump(); // invalid UTF-8 must never escape truncation
  }
  query["include_graph"] = true;
  query["token_budget"] = 3000;
  Expect(store.GraphActivity(access).at("events").empty(),
         "operator inspection must not emit model activity");
  query["_retrieval_trace"] = {{"origin", "model_retrieval"},
                               {"request_id", "index-trace"},
                               {"plane_id", "owner"},
                               {"scope_ids", json::array({"team"})}};
  store.Context(query);
  const auto events = store.GraphActivity(access).at("events");
  bool traversed = false;
  for (const auto &event : events)
    traversed |= event.at("type") == "edge.traversed";
  Expect(traversed && events.dump().find("secret") == std::string::npos,
         "real model traversal must publish authorized index edge activity");
  store.DeleteBlock("visible", json::object());
  const auto retained_activity = store.GraphActivity(access);
  for (const auto &event : retained_activity.at("events"))
    Expect(event.value("type", "") != "edge.traversed",
           "deleted links must no longer be exposed by retained activity");
}

void GraphActivityTest() {
  const TempStoreDirectory directory;
  naim::knowledge_runtime::KnowledgeStore store(directory.StorePath()); store.Open();
  store.WriteBlock({{"block_id", "activity-a"}, {"knowledge_id", "activity-a"}, {"plane_id", "activity-plane"},
    {"title", "Activity evidence"}, {"body", "Known activity evidence"}, {"scope_ids", nlohmann::json::array({"team"})}});
  store.WriteBlock({{"block_id", "activity-b"}, {"knowledge_id", "activity-b"}, {"plane_id", "activity-plane"},
    {"title", "Neighbor evidence"}, {"body", "Related evidence"}, {"scope_ids", nlohmann::json::array({"team"})}});
  store.WriteRelation({{"relation_id", "activity-link"}, {"from_block_id", "activity-a"}, {"to_block_id", "activity-b"}});
  const auto before = store.Status("test").at("latest_event_sequence");
  const nlohmann::json trace{{"origin", "model_retrieval"}, {"request_id", "request-test"},
    {"trace_id", "request-test"}, {"span_id", "request-test:knowledge"}, {"plane_id", "activity-plane"},
    {"scope_ids", nlohmann::json::array({"team"})}};
  nlohmann::json request{{"query", "Known"}, {"plane_id", "activity-plane"},
    {"scope_ids", nlohmann::json::array({"team"})}};
  store.Context(request);
  Expect(store.GraphActivity(request).at("events").empty(), "UI context inspection must not produce model activity");
  request["_retrieval_trace"] = trace;
  store.Context(request);
  bool context_traversal = false;
  const auto context_activity = store.GraphActivity(request);
  for (const auto& event : context_activity.at("events"))
    context_traversal |= event.value("type", "") == "edge.traversed";
  Expect(context_traversal, "model context must record actual bounded graph expansion, without an extra UI graph read");
  auto graph_request = request; graph_request["center_id"] = "activity-a"; graph_request["depth"] = 1;
  store.GraphNeighborhood(graph_request);
  auto included = request; included["block_ids"] = nlohmann::json::array({"activity-a"});
  store.RecordContextIncluded(included);
  const auto activity = store.GraphActivity(request);
  std::set<std::string> types;
  for (const auto& event : activity.at("events")) {
    types.insert(event.at("type").get<std::string>());
    Expect(!event.contains("body") && !event.contains("query") && !event.contains("scope_ids"),
           "activity must omit content, queries, and internal scope metadata");
  }
  Expect(types.contains("retrieval.started") && types.contains("node.matched") && types.contains("node.read") &&
         types.contains("edge.traversed") && types.contains("context.included") && types.contains("retrieval.completed"),
         "observed retrieval must expose search, reads, traversal, and included context");
  auto hidden = request; hidden["scope_ids"] = nlohmann::json::array({"other"});
  Expect(store.GraphActivity(hidden).at("events").empty(), "other scopes must not receive this retrieval trace");
  auto resumed = request; resumed["since_sequence"] = activity.at("next_sequence"); resumed["stream_id"] = activity.at("stream_id");
  Expect(store.GraphActivity(resumed).at("events").empty(), "activity cursors must not replay delivered events");
  resumed["stream_id"] = "previous-process";
  Expect(store.GraphActivity(resumed).at("gap") == true, "a runtime restart must produce an explicit trace gap");
  for (int index = 0; index < 10005; ++index) store.RecordGraphActivity(request, "node.read", "activity-a");
  const auto bounded = store.GraphActivity(request);
  Expect(bounded.at("gap") == true && bounded.at("events").size() <= 512, "retention and response limits must be explicit");
  Expect(store.Status("test").at("latest_event_sequence") == before, "retrieval telemetry must not append canonical knowledge events");
}

void HeadUsageMergeTest() {
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  const std::string key = "heads:usage-merge";
  const nlohmann::json original{{"knowledge_id", "usage-merge"},
                                {"head_block_id", "usage-block"},
                                {"version_id", "v7"},
                                {"content_hash", "hash"},
                                {"created_at_utc", 10},
                                {"updated_at_utc", 20},
                                {"expires_at_utc", 9000},
                                {"prune_flag", true},
                                {"extra", nlohmann::json{{"preserve", true}}}};
  auto expected = original;
  expected["updated_at_utc"] = 1999;
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    repository.PutJson(key, original);
    repository.MergeJson(key, {{"updated_at_utc", 50}});
    repository.MergeJson(key, {{"updated_at_utc", 30}});
    auto interim = original;
    interim["updated_at_utc"] = 50;
    Expect(
        repository.GetJson(key) == interim,
        "usage merge must preserve all other head fields and the latest time");
    std::vector<std::future<void>> writers;
    for (int worker = 0; worker < 8; ++worker) {
      writers.push_back(std::async(std::launch::async, [&, worker] {
        for (int index = worker; index < 1000; index += 8) {
          repository.MergeJson(key, {{"updated_at_utc", 1000 + index}});
        }
      }));
    }
    for (auto &writer : writers)
      writer.get();
    Expect(repository.GetJson(key) == expected,
           "concurrent usage merges must preserve the maximum timestamp");
    repository.MergeJson("heads:missing", {{"updated_at_utc", 500}});
    Expect(!repository.GetJson("heads:missing"),
           "usage tracking must not create a missing head");
    for (const auto &invalid :
         {nlohmann::json{{"updated_at_utc", -1}},
          nlohmann::json{{"updated_at_utc", "invalid"}},
          nlohmann::json{{"head_block_id", "replacement"}}}) {
      bool rejected = false;
      try {
        repository.MergeJson(key, invalid);
      } catch (const std::invalid_argument &) {
        rejected = true;
      }
      Expect(rejected,
             "invalid usage operands must be rejected before writing");
    }
    repository.CompactStorage(true);
    Expect(repository.GetJson(key) == expected,
           "compaction must preserve merged head metadata");
    repository.MergeJson(key, {{"updated_at_utc", 1500}});
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path, true);
    repository.Open();
    Expect(repository.GetJson(key) == expected,
           "read-only reopen must use the same merge operator");
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    Expect(repository.GetJson(key) == expected,
           "writable reopen must preserve merged head metadata");
  }
}

void BlockUsageReadTest() {
  const TempStoreDirectory temp_store;
  const auto store_path = temp_store.StorePath();
  nlohmann::json saved_block;
  {
    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    const auto created = store.WriteBlock(
        {{"block_id", "usage-read"},
         {"knowledge_id", "usage-read-knowledge"},
         {"title", "Usage tracking"},
         {"body", "Retain this block."},
         {"scope_ids", nlohmann::json::array({"scope.default"})}});
    saved_block = created.at("block");
    store.UpdateHead("usage-read-knowledge",
                     {{"head_block_id", "usage-read"},
                      {"created_at_utc", 100},
                      {"updated_at_utc", 100},
                      {"expires_at_utc", 9000}},
                     true);
    auto expected = store.ResolveHead("usage-read-knowledge").at("head");
    const auto sequence =
        store.Status("usage-test").at("latest_event_sequence");
    const auto read = store.ReadBlockForUsing("usage-read");
    Expect(read.at("block") == saved_block,
           "usage read must return the original block");
    const auto head = store.ResolveHead("usage-read-knowledge").at("head");
    Expect(head.at("updated_at_utc") > 100,
           "usage read must get knowledge_id from the nested block");
    expected["updated_at_utc"] = head.at("updated_at_utc");
    Expect(head == expected, "usage read must only update the usage timestamp");
    Expect(store.Status("usage-test").at("latest_event_sequence") == sequence,
           "usage reads must not create knowledge revision events");
    auto next_block = saved_block;
    next_block["block_id"] = "usage-read-next";
    next_block["version_id"] = "v2";
    store.WriteBlock(next_block);
    store.ReadBlockForUsing("usage-read");
    Expect(store.ResolveHead("usage-read-knowledge")
                   .at("head")
                   .at("head_block_id") == "usage-read-next",
           "reading an old block must not replace the current head");
    Expect(store.ReadBlockForUsing("missing").value("error", "") == "not_found",
           "missing usage reads must retain the not-found result");
    store.DeleteBlock("usage-read-next", nlohmann::json::object());
    Expect(store.ReadBlockForUsing("usage-read-next").value("status", "") ==
               "deleted",
           "deleted blocks must not receive usage updates");
  }
  {
    naim::knowledge_runtime::RocksDbJsonRepository repository(store_path);
    repository.Open();
    repository.PutJson("heads:usage-read-knowledge",
                       {{"head_block_id", "usage-read"},
                        {"knowledge_id", "usage-read-knowledge"},
                        {"updated_at_utc", "invalid"}});
    auto orphan = saved_block;
    orphan["knowledge_id"] = "orphan-knowledge";
    orphan["block_id"] = "orphan-block";
    repository.PutJson("blocks:orphan-block", orphan);
  }
  {
    naim::knowledge_runtime::KnowledgeStore store(store_path);
    store.Open();
    Expect(store.ReadBlockForUsing("usage-read").at("block") == saved_block,
           "usage accounting failure must not fail a successful block read");
    Expect(store.ReadBlockForUsing("orphan-block").contains("block"),
           "a block without a head must remain readable");
    Expect(store.ResolveHead("orphan-knowledge").at("head").is_null(),
           "reading a block without a head must not create an incomplete head");
  }
}

}  // namespace

int knowledge_store_tests() {
  HeadUsageMergeTest();
  BlockUsageReadTest();
  IndexLinksTest();
  IndexLinksPrivacyContextTest();
  IndexLinksResumeTest();
  GraphActivityTest();
  GraphReadTest();
  StructureScanTest();
  MainStoreTest();
  StorageCompressionTest();
  LogSegmentIdempotencyRestartTest();
  LegacyLineageBaselineMigrationTest();
  LightweightIndexTest();
  UnicodeIndexUpgradeTest();
  UnicodeAndFrequentTermsTest();
  PlaneScopedRetrievalTest();
  ScopedCandidateIsolationTest();
  RetrievalScanStaysInItsTermTest();
  RecalculatingUsageIndicesTest();
  SourceIndexMaintenanceTest();
  RestoredRecordsSurviveCleanupTest();
  IngestSourceRequiresLiveBlockAndMatchingScopesTest();
  SearchUsesCurrentSourceRevisionTest();
  TermRangeRebuildTest();
  SubjectMemoryVersionTest();
  OwnerScopeIsolationTest();
  ProtectedReadRoutesTest();
  PlaneClientSyncExportTest();
  PlaneClientSyncPushTest();
  PlaneRecordWriteTest();
  InvalidOverlayDoesNotStopReplicaMergeTest();
  PrivateRecordWriteTest();
  OwnerCandidateBudgetTest();
  ReadOnlyArchiveTest();

  return 0;
}

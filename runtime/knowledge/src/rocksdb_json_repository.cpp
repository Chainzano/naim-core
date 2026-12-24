#include "naim/runtime/knowledge/rocksdb_json_repository.h"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <string>

#include <rocksdb/cache.h>
#include <rocksdb/db.h>
#include <rocksdb/filter_policy.h>
#include <rocksdb/iterator.h>
#include <rocksdb/merge_operator.h>
#include <rocksdb/options.h>
#include <rocksdb/slice_transform.h>
#include <rocksdb/table.h>
#include <rocksdb/version.h>
#include <rocksdb/utilities/write_batch_with_index.h>
#include <rocksdb/write_batch.h>

namespace naim::knowledge_runtime {
namespace {

constexpr const char* kRetrievalColumnFamily = "retrieval_v2";
constexpr const char *kIndexColumnFamily = "index_links";
constexpr std::size_t kRetrievalPrefixLength = 134;
constexpr const char* kStorageCompressionProfileKey =
    "meta:storage_compression_profile";
constexpr const char* kStorageCompressionProfile = "lz4-zstd1-v1";

bool IsUsageUpdate(const std::string &key, const nlohmann::json &value) {
  return key.starts_with("heads:") && value.is_object() && value.size() == 1 &&
         value.contains("updated_at_utc") &&
         value.at("updated_at_utc").is_number_integer() &&
         value.at("updated_at_utc") >= 0;
}

class HeadUsageMergeOperator final : public rocksdb::AssociativeMergeOperator {
public:
  bool Merge(const rocksdb::Slice &key, const rocksdb::Slice *existing,
             const rocksdb::Slice &operand, std::string *output,
             rocksdb::Logger *) const override {
    try {
      const auto update = nlohmann::json::parse(operand.ToString());
      if (!IsUsageUpdate(key.ToString(), update))
        return false;
      auto head = existing ? nlohmann::json::parse(existing->ToString())
                           : nlohmann::json::object();
      if (!head.is_object())
        return false;
      if (head.contains("updated_at_utc") &&
          (!head.at("updated_at_utc").is_number_integer() ||
           head.at("updated_at_utc") < 0))
        return false;
      if (!head.contains("updated_at_utc") ||
          head.at("updated_at_utc") < update.at("updated_at_utc")) {
        head["updated_at_utc"] = update.at("updated_at_utc");
      }
      *output = head.dump();
      return true;
    } catch (...) {
      // RocksDB callbacks must not propagate exceptions.
      return false;
    }
  }

  const char *Name() const override { return "naim.HeadUsageMergeOperator.v1"; }
};

int ReadBoundedInt(
    const char* name,
    int fallback,
    int minimum,
    int maximum) {
  const char* raw_value = std::getenv(name);
  if (raw_value == nullptr || std::string(raw_value).empty()) {
    return fallback;
  }
  try {
    const int value = std::stoi(raw_value);
    return std::clamp(value, minimum, maximum);
  } catch (...) {
    return fallback;
  }
}

}  // namespace

RocksDbJsonRepository::RocksDbJsonRepository(std::filesystem::path store_path, bool read_only)
    : store_path_(std::move(store_path)), read_only_(read_only) {}

RocksDbJsonRepository::~RocksDbJsonRepository() {
  if (db_) {
    for (auto* handle : column_family_handles_) {
      if (handle != nullptr) {
        db_->DestroyColumnFamilyHandle(handle);
      }
    }
  }
}

RocksDbJsonRepository::ReadView::ReadView(rocksdb::DB *db,
                                          rocksdb::ColumnFamilyHandle *index)
    : db_(db), snapshot_(db->GetSnapshot()), index_(index) {}
RocksDbJsonRepository::ReadView::~ReadView() {
  iterator_.reset();
  index_iterator_.reset();
  db_->ReleaseSnapshot(snapshot_);
}
std::unique_ptr<RocksDbJsonRepository::ReadView> RocksDbJsonRepository::CreateReadView() const {
  return std::make_unique<ReadView>(db_.get(), index_column_family_);
}
std::optional<std::string> RocksDbJsonRepository::ReadView::GetRaw(const std::string& key) const {
  rocksdb::ReadOptions options;
  options.snapshot = snapshot_;
  std::string value;
  const auto status = db_->Get(options, key, &value);
  if (status.IsNotFound()) return std::nullopt;
  RocksDbJsonRepository::CheckStatus(status, "graph snapshot read");
  return value;
}
std::optional<nlohmann::json> RocksDbJsonRepository::ReadView::GetJson(const std::string& key) const {
  const auto value = GetRaw(key);
  if (!value) return std::nullopt;
  return nlohmann::json::parse(*value);
}
std::vector<std::pair<std::string, nlohmann::json>>
RocksDbJsonRepository::ReadView::ScanJsonPage(const std::string& prefix,
    const std::string& after, std::size_t limit) const {
  if (!iterator_) {
    rocksdb::ReadOptions options;
    options.snapshot = snapshot_;
    options.fill_cache = false;
    iterator_.reset(db_->NewIterator(options));
  }
  auto* iterator = iterator_.get();
  iterator->Seek(after.empty() ? prefix : after);
  if (!after.empty() && iterator->Valid() && iterator->key().ToString() == after) iterator->Next();
  std::vector<std::pair<std::string, nlohmann::json>> rows;
  for (; iterator->Valid() && rows.size() < limit; iterator->Next()) {
    const auto key = iterator->key().ToString();
    if (!key.starts_with(prefix)) break;
    rows.emplace_back(key, nlohmann::json::parse(iterator->value().ToString()));
  }
  RocksDbJsonRepository::CheckStatus(iterator->status(), "graph snapshot scan");
  return rows;
}

std::optional<nlohmann::json>
RocksDbJsonRepository::ReadView::GetIndexJson(const std::string &key) const {
  if (!index_)
    return std::nullopt;
  rocksdb::ReadOptions options;
  options.snapshot = snapshot_;
  std::string value;
  const auto status = db_->Get(options, index_, key, &value);
  if (status.IsNotFound())
    return std::nullopt;
  RocksDbJsonRepository::CheckStatus(status, "read index link snapshot");
  return nlohmann::json::parse(value);
}

std::vector<std::pair<std::string, nlohmann::json>>
RocksDbJsonRepository::ReadView::ScanIndexJsonPage(const std::string &prefix,
                                                   const std::string &after,
                                                   std::size_t limit) const {
  if (!index_)
    return {};
  if (!index_iterator_) {
    rocksdb::ReadOptions options;
    options.snapshot = snapshot_;
    options.fill_cache = false;
    index_iterator_.reset(db_->NewIterator(options, index_));
  }
  auto *iterator = index_iterator_.get();
  iterator->Seek(after.empty() ? prefix : after);
  if (!after.empty() && iterator->Valid() &&
      iterator->key().ToString() == after)
    iterator->Next();
  std::vector<std::pair<std::string, nlohmann::json>> result;
  for (; iterator->Valid() && result.size() < limit; iterator->Next()) {
    const auto key = iterator->key().ToString();
    if (!key.starts_with(prefix))
      break;
    result.emplace_back(key,
                        nlohmann::json::parse(iterator->value().ToString()));
  }
  RocksDbJsonRepository::CheckStatus(iterator->status(),
                                     "scan index link snapshot");
  return result;
}

void RocksDbJsonRepository::PutIndex(rocksdb::WriteBatchBase &batch,
                                     const std::string &key,
                                     const nlohmann::json &value) const {
  RequireWritable();
  if (!index_column_family_)
    throw std::runtime_error("index link family unavailable");
  batch.Put(index_column_family_, key, value.dump());
}

void RocksDbJsonRepository::DeleteIndex(rocksdb::WriteBatchBase &batch,
                                        const std::string &key) const {
  RequireWritable();
  if (!index_column_family_)
    throw std::runtime_error("index link family unavailable");
  batch.Delete(index_column_family_, key);
}

void RocksDbJsonRepository::Open() {
  if (read_only_) {
    if (!std::filesystem::is_directory(store_path_)) {
      throw std::runtime_error("read-only knowledge store does not exist");
    }
  } else {
    std::filesystem::create_directories(store_path_);
  }
  rocksdb::Options options;
  options.create_if_missing = !read_only_;
  options.create_missing_column_families = !read_only_;
  options.max_open_files = ReadBoundedInt(
      "NAIM_KNOWLEDGE_ROCKSDB_MAX_OPEN_FILES", 256, 64, 4096);
  options.max_background_jobs = ReadBoundedInt(
      "NAIM_KNOWLEDGE_ROCKSDB_BACKGROUND_JOBS", 2, 1, 16);
  configured_write_buffer_bytes_ = static_cast<std::uint64_t>(ReadBoundedInt(
      "NAIM_KNOWLEDGE_ROCKSDB_WRITE_BUFFER_MB", 16, 4, 256)) * 1024U * 1024U;
  options.write_buffer_size = configured_write_buffer_bytes_;
  options.max_write_buffer_number = 2;
  options.min_write_buffer_number_to_merge = 1;
  configured_wal_limit_bytes_ = static_cast<std::uint64_t>(ReadBoundedInt(
      "NAIM_KNOWLEDGE_ROCKSDB_MAX_WAL_MB", 128, 32, 4096)) * 1024U * 1024U;
  options.max_total_wal_size = configured_wal_limit_bytes_;
  options.keep_log_file_num = 5;
  options.max_log_file_size = 10U * 1024U * 1024U;
  options.log_file_time_to_roll = 24U * 60U * 60U;
  options.level_compaction_dynamic_level_bytes = true;
  options.compression = rocksdb::kLZ4Compression;
  options.bottommost_compression = rocksdb::kZSTD;
  options.bottommost_compression_opts.enabled = true;
  options.bottommost_compression_opts.level = 1;
  rocksdb::BlockBasedTableOptions table_options;
  configured_block_cache_bytes_ = static_cast<std::uint64_t>(ReadBoundedInt(
      "NAIM_KNOWLEDGE_ROCKSDB_BLOCK_CACHE_MB", 64, 8, 2048)) * 1024U * 1024U;
  table_options.block_cache = rocksdb::NewLRUCache(configured_block_cache_bytes_);
  table_options.filter_policy.reset(rocksdb::NewBloomFilterPolicy(10, false));
  table_options.cache_index_and_filter_blocks = true;
  table_options.pin_l0_filter_and_index_blocks_in_cache = true;
  options.table_factory.reset(rocksdb::NewBlockBasedTableFactory(table_options));
  std::vector<std::string> column_family_names;
  const auto list_status = rocksdb::DB::ListColumnFamilies(
      rocksdb::DBOptions(options), store_path_.string(), &column_family_names);
  if (!list_status.ok()) {
    if (read_only_) {
      CheckStatus(list_status, "list read-only knowledge column families");
    }
    column_family_names = {rocksdb::kDefaultColumnFamilyName};
  }
  if (std::find(column_family_names.begin(), column_family_names.end(), kRetrievalColumnFamily) ==
      column_family_names.end()) {
    if (read_only_) {
      throw std::runtime_error("read-only knowledge store has no retrieval index");
    }
    column_family_names.push_back(kRetrievalColumnFamily);
  }

  if (!read_only_ &&
      std::find(column_family_names.begin(), column_family_names.end(),
                kIndexColumnFamily) == column_family_names.end()) {
    column_family_names.push_back(kIndexColumnFamily);
  }

  std::vector<rocksdb::ColumnFamilyDescriptor> descriptors;
  descriptors.reserve(column_family_names.size());
  for (const auto& name : column_family_names) {
    rocksdb::ColumnFamilyOptions column_options(options);
    if (name == rocksdb::kDefaultColumnFamilyName) {
      column_options.merge_operator =
          std::make_shared<HeadUsageMergeOperator>();
    }
    if (name == kRetrievalColumnFamily) {
      column_options.prefix_extractor.reset(
          rocksdb::NewFixedPrefixTransform(kRetrievalPrefixLength));
      column_options.memtable_prefix_bloom_size_ratio = 0.1;
    }
    descriptors.emplace_back(name, column_options);
  }
#if ROCKSDB_MAJOR >= 10
  auto* opened_db = &db_;
#else
  rocksdb::DB* raw_db = nullptr;
  auto* opened_db = &raw_db;
#endif
  if (read_only_) {
    CheckStatus(rocksdb::DB::OpenForReadOnly(
                    rocksdb::DBOptions(options), store_path_.string(), descriptors,
                    &column_family_handles_, opened_db),
                "open read-only rocksdb knowledge store");
  } else {
    CheckStatus(rocksdb::DB::Open(rocksdb::DBOptions(options), store_path_.string(),
                                  descriptors, &column_family_handles_, opened_db),
                "open rocksdb knowledge store");
  }
#if ROCKSDB_MAJOR < 10
  db_.reset(raw_db);
#endif
  for (std::size_t index = 0; index < descriptors.size(); ++index) {
    if (descriptors[index].name == kRetrievalColumnFamily) {
      retrieval_column_family_ = column_family_handles_[index];
    }
    if (descriptors[index].name == kIndexColumnFamily) {
      index_column_family_ = column_family_handles_[index];
    }
  }
  if (retrieval_column_family_ == nullptr) {
    throw std::runtime_error("open rocksdb knowledge store: retrieval column family is missing");
  }
}

nlohmann::json RocksDbJsonRepository::StorageMetrics() const {
  nlohmann::json metrics = nlohmann::json::object();
  const auto append_property = [&](const char* property, const char* output_name) {
    std::uint64_t value = 0;
    metrics[output_name] = db_->GetAggregatedIntProperty(property, &value) ? value : 0;
  };
  append_property("rocksdb.estimate-live-data-size", "estimated_live_data_bytes");
  append_property("rocksdb.total-sst-files-size", "total_sst_bytes");
  append_property("rocksdb.live-sst-files-size", "live_sst_bytes");
  append_property("rocksdb.size-all-mem-tables", "memtable_bytes");
  append_property("rocksdb.estimate-table-readers-mem", "table_reader_bytes");
  append_property("rocksdb.block-cache-usage", "block_cache_usage_bytes");
  append_property("rocksdb.block-cache-capacity", "block_cache_capacity_bytes");
  append_property("rocksdb.num-live-versions", "live_versions");
  append_property("rocksdb.estimate-num-keys", "estimated_key_count");
  metrics["configured_block_cache_bytes"] = configured_block_cache_bytes_;
  metrics["configured_write_buffer_bytes"] = configured_write_buffer_bytes_;
  metrics["configured_wal_limit_bytes"] = configured_wal_limit_bytes_;
  metrics["configured_compression"] = "lz4";
  metrics["configured_bottommost_compression"] = "zstd-1";
  return metrics;
}

nlohmann::json RocksDbJsonRepository::CompactStorage(bool force) {
  RequireWritable();
  const std::lock_guard maintenance_lock(maintenance_mutex_);
  if (!force && GetRaw(kStorageCompressionProfileKey).value_or("") ==
      kStorageCompressionProfile) {
    return nlohmann::json{
        {"status", "skipped"},
        {"reason", "compression_profile_already_applied"},
        {"storage", StorageMetrics()},
    };
  }
  const auto before = StorageMetrics();
  rocksdb::FlushOptions flush_options;
  flush_options.wait = true;
  CheckStatus(
      db_->Flush(flush_options, column_family_handles_),
      "flush rocksdb before storage compaction");

  rocksdb::CompactRangeOptions compact_options;
  compact_options.bottommost_level_compaction =
      rocksdb::BottommostLevelCompaction::kForceOptimized;
  compact_options.max_subcompactions = 2;
  for (auto* handle : column_family_handles_) {
    CheckStatus(
        db_->CompactRange(compact_options, handle, nullptr, nullptr),
        "compact rocksdb column family " + handle->GetName());
  }
  PutRaw(kStorageCompressionProfileKey, kStorageCompressionProfile);
  return nlohmann::json{
      {"status", "completed"},
      {"forced", force},
      {"before", before},
      {"after", StorageMetrics()},
  };
}

std::optional<std::string> RocksDbJsonRepository::GetRaw(const std::string& key,
    rocksdb::WriteBatchWithIndex* pending) const {
  std::string value;
  const auto status = pending
      ? pending->GetFromBatchAndDB(db_.get(), rocksdb::ReadOptions{}, key, &value)
      : db_->Get(rocksdb::ReadOptions{}, key, &value);
  if (status.IsNotFound()) {
    return std::nullopt;
  }
  CheckStatus(status, "rocksdb get " + key);
  return value;
}

std::vector<std::optional<std::string>> RocksDbJsonRepository::MultiGetRaw(
    const std::vector<std::string>& keys) const {
  if (keys.empty()) {
    return {};
  }
  std::vector<rocksdb::Slice> slices;
  slices.reserve(keys.size());
  for (const auto& key : keys) {
    slices.emplace_back(key);
  }
  std::vector<std::string> values;
  const auto statuses = db_->MultiGet(rocksdb::ReadOptions{}, slices, &values);
  std::vector<std::optional<std::string>> output;
  output.reserve(keys.size());
  for (std::size_t index = 0; index < statuses.size(); ++index) {
    if (statuses[index].IsNotFound()) {
      output.emplace_back(std::nullopt);
      continue;
    }
    CheckStatus(statuses[index], "rocksdb multi-get " + keys[index]);
    output.emplace_back(std::move(values[index]));
  }
  return output;
}

void RocksDbJsonRepository::PutRaw(const std::string& key, const std::string& value) {
  RequireWritable();
  CheckStatus(db_->Put(rocksdb::WriteOptions{}, key, value), "rocksdb put " + key);
}

std::optional<nlohmann::json> RocksDbJsonRepository::GetJson(const std::string& key,
    rocksdb::WriteBatchWithIndex* pending) const {
  const auto value = GetRaw(key, pending);
  if (!value.has_value()) {
    return std::nullopt;
  }
  return ParseJsonOr(*value, nlohmann::json::object());
}

std::optional<nlohmann::json> RocksDbJsonRepository::GetIndexJson(
    const std::string& key, rocksdb::WriteBatchWithIndex& pending) const {
  if (!index_column_family_) {
    return std::nullopt;
  }
  std::string value;
  const auto status = pending.GetFromBatchAndDB(
      db_.get(), rocksdb::ReadOptions{}, index_column_family_, key, &value);
  if (status.IsNotFound()) {
    return std::nullopt;
  }
  CheckStatus(status, "rocksdb get index " + key);
  return nlohmann::json::parse(value);
}

std::vector<std::optional<nlohmann::json>> RocksDbJsonRepository::MultiGetJson(
    const std::vector<std::string>& keys) const {
  auto values = MultiGetRaw(keys);
  std::vector<std::optional<nlohmann::json>> output;
  output.reserve(values.size());
  for (auto& value : values) {
    if (value.has_value()) {
      output.emplace_back(ParseJsonOr(*value, nlohmann::json::object()));
    } else {
      output.emplace_back(std::nullopt);
    }
  }
  return output;
}

void RocksDbJsonRepository::PutJson(
    const std::string& key,
    const nlohmann::json& value) {
  RequireWritable();
  CheckStatus(db_->Put(rocksdb::WriteOptions{}, key, value.dump()), "rocksdb put " + key);
}

void RocksDbJsonRepository::MergeJson(const std::string &key, const nlohmann::json &value) {
  RequireWritable();
  if (!IsUsageUpdate(key, value)) {
    throw std::invalid_argument(
        "knowledge merge requires a head usage timestamp");
  }
  const auto head = GetJson(key);
  if (!head || !head->is_object() || !head->contains("head_block_id"))
    return;
  if (head->contains("updated_at_utc") &&
      (!head->at("updated_at_utc").is_number_integer() ||
       head->at("updated_at_utc") < 0)) {
    throw std::runtime_error("knowledge head usage timestamp is invalid");
  }
  CheckStatus(db_->Merge(rocksdb::WriteOptions{}, key, value.dump()), "rocksdb merge " + key);
}


void RocksDbJsonRepository::Write(
    rocksdb::WriteBatch& batch,
    const std::string& action) {
  RequireWritable();
  CheckStatus(db_->Write(rocksdb::WriteOptions{}, &batch), action);
}

std::vector<std::string> RocksDbJsonRepository::ScanKeys(
    const std::string& prefix,
    std::size_t limit) const {
  std::vector<std::string> keys;
  if (limit == 0) {
    return keys;
  }
  keys.reserve(std::min<std::size_t>(limit, 1024));
  rocksdb::ReadOptions options;
  options.fill_cache = false;
  std::unique_ptr<rocksdb::Iterator> iterator(db_->NewIterator(options));
  for (iterator->Seek(prefix);
       iterator->Valid() && keys.size() < limit;
       iterator->Next()) {
    const std::string key = iterator->key().ToString();
    if (!HasPrefix(key, prefix)) {
      break;
    }
    keys.push_back(key);
  }
  CheckStatus(iterator->status(), "rocksdb key scan " + prefix);
  return keys;
}

std::vector<std::pair<std::string, std::string>> RocksDbJsonRepository::ScanRaw(
    const std::string& prefix) const {
  std::vector<std::pair<std::string, std::string>> rows;
  rocksdb::ReadOptions options;
  options.fill_cache = false;
  std::unique_ptr<rocksdb::Iterator> iterator(db_->NewIterator(options));
  for (iterator->Seek(prefix); iterator->Valid(); iterator->Next()) {
    const std::string key = iterator->key().ToString();
    if (!HasPrefix(key, prefix)) {
      break;
    }
    rows.emplace_back(key, iterator->value().ToString());
  }
  CheckStatus(iterator->status(), "rocksdb scan " + prefix);
  return rows;
}

std::vector<std::pair<std::string, std::string>> RocksDbJsonRepository::ScanRawPage(
    const std::string& prefix,
    const std::string& start_after,
    std::size_t limit) const {
  std::vector<std::pair<std::string, std::string>> rows;
  if (limit == 0) {
    return rows;
  }
  rows.reserve(limit);
  rocksdb::ReadOptions options;
  options.fill_cache = false;
  std::unique_ptr<rocksdb::Iterator> iterator(db_->NewIterator(options));
  iterator->Seek(start_after.empty() ? prefix : start_after);
  if (!start_after.empty() && iterator->Valid() &&
      iterator->key().ToString() == start_after) {
    iterator->Next();
  }
  for (; iterator->Valid() && rows.size() < limit; iterator->Next()) {
    const std::string key = iterator->key().ToString();
    if (!HasPrefix(key, prefix)) {
      break;
    }
    rows.emplace_back(key, iterator->value().ToString());
  }
  CheckStatus(iterator->status(), "rocksdb paged raw scan " + prefix);
  return rows;
}

std::vector<std::pair<std::string, nlohmann::json>> RocksDbJsonRepository::ScanJson(
    const std::string& prefix) const {
  std::vector<std::pair<std::string, nlohmann::json>> rows;
  rocksdb::ReadOptions options;
  options.fill_cache = false;
  std::unique_ptr<rocksdb::Iterator> iterator(db_->NewIterator(options));
  for (iterator->Seek(prefix); iterator->Valid(); iterator->Next()) {
    const std::string key = iterator->key().ToString();
    if (!HasPrefix(key, prefix)) {
      break;
    }
    rows.emplace_back(
        key,
        ParseJsonOr(iterator->value().ToString(), nlohmann::json::object()));
  }
  CheckStatus(iterator->status(), "rocksdb JSON scan " + prefix);
  return rows;
}

std::vector<std::pair<std::string, nlohmann::json>> RocksDbJsonRepository::ScanJsonPage(
    const std::string& prefix,
    const std::string& start_after,
    std::size_t limit) const {
  std::vector<std::pair<std::string, nlohmann::json>> rows;
  if (limit == 0) {
    return rows;
  }
  rows.reserve(limit);
  rocksdb::ReadOptions options;
  options.fill_cache = false;
  std::unique_ptr<rocksdb::Iterator> iterator(db_->NewIterator(options));
  iterator->Seek(start_after.empty() ? prefix : start_after);
  if (!start_after.empty() && iterator->Valid() &&
      iterator->key().ToString() == start_after) {
    iterator->Next();
  }
  for (; iterator->Valid() && rows.size() < limit; iterator->Next()) {
    const std::string key = iterator->key().ToString();
    if (!HasPrefix(key, prefix)) {
      break;
    }
    rows.emplace_back(
      key,
      ParseJsonOr(iterator->value().ToString(), nlohmann::json::object()));
  }
  CheckStatus(iterator->status(), "rocksdb paged scan " + prefix);
  return rows;
}

std::vector<std::string> RocksDbJsonRepository::ScanRetrievalKeys(
    const std::string& prefix,
    std::size_t limit) const {
  std::vector<std::string> keys;
  if (limit == 0 || retrieval_column_family_ == nullptr) {
    return keys;
  }
  keys.reserve(std::min<std::size_t>(limit, 1024));
  // The retrieval column family is opened with a fixed-prefix extractor
  // (kRetrievalPrefixLength). RocksDB applies the extractor to the seek
  // key while prefix_same_as_start is set, and FixedPrefixTransform
  // asserts on seek keys shorter than the prefix domain. Prefixes that
  // are shorter than kRetrievalPrefixLength (for example the bare "s:"
  // used to purge legacy scoped index keys) therefore fall back to a
  // full scan with user-level prefix filtering.
  const bool seekable = prefix.size() >= kRetrievalPrefixLength;
  // A scoped key has its term after the fixed prefix. Without an upper bound,
  // the scan for a term with no keys reads the next terms of the scope and
  // their deletion marks. A term prefix ends with ":", so this is its end.
  std::string end = prefix;
  rocksdb::Slice upper_bound;
  rocksdb::ReadOptions options;
  options.fill_cache = false;
  if (seekable) {
    ++end.back();
    upper_bound = end;
    options.prefix_same_as_start = true;
    options.iterate_upper_bound = &upper_bound;
  }
  std::unique_ptr<rocksdb::Iterator> iterator(
      db_->NewIterator(options, retrieval_column_family_));
  if (seekable) {
    iterator->Seek(prefix);
  } else {
    iterator->SeekToFirst();
  }
  bool in_range = false;
  for (; iterator->Valid() && keys.size() < limit; iterator->Next()) {
    const std::string key = iterator->key().ToString();
    if (!HasPrefix(key, prefix)) {
      if (in_range) {
        break;
      }
      continue;
    }
    in_range = true;
    keys.push_back(key);
  }
  CheckStatus(iterator->status(), "rocksdb retrieval key scan " + prefix);
  return keys;
}

void RocksDbJsonRepository::PutRetrieval(
    rocksdb::WriteBatchBase& batch,
    const std::string& key,
    const std::string& value) const {
  if (retrieval_column_family_ == nullptr) {
    throw std::runtime_error("retrieval column family is unavailable");
  }
  batch.Put(retrieval_column_family_, key, value);
}

void RocksDbJsonRepository::DeleteRetrieval(
    rocksdb::WriteBatchBase& batch,
    const std::string& key) const {
  if (retrieval_column_family_ == nullptr) {
    throw std::runtime_error("retrieval column family is unavailable");
  }
  batch.Delete(retrieval_column_family_, key);
}

void RocksDbJsonRepository::RequireWritable() const {
  if (read_only_) {
    throw std::runtime_error("knowledge archive is read-only");
  }
}

void RocksDbJsonRepository::CheckStatus(
    const rocksdb::Status& status,
    const std::string& action) {
  if (!status.ok()) {
    throw std::runtime_error(action + ": " + status.ToString());
  }
}

nlohmann::json RocksDbJsonRepository::ParseJsonOr(
    const std::string& text,
    nlohmann::json fallback) {
  if (text.empty()) {
    return fallback;
  }
  const auto parsed = nlohmann::json::parse(text, nullptr, false);
  return parsed.is_discarded() ? fallback : parsed;
}

bool RocksDbJsonRepository::HasPrefix(
    const std::string& value,
    const std::string& prefix) {
  return value.rfind(prefix, 0) == 0;
}

}  // namespace naim::knowledge_runtime

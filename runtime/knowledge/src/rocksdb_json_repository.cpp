#include "knowledge/rocksdb_json_repository.h"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <thread>

#include <rocksdb/cache.h>
#include <rocksdb/db.h>
#include <rocksdb/filter_policy.h>
#include <rocksdb/iterator.h>
#include <rocksdb/options.h>
#include <rocksdb/table.h>
#include <rocksdb/write_batch.h>

namespace naim::knowledge_runtime {
namespace {

int ReadMaxOpenFiles() {
  const char* raw_value = std::getenv("NAIM_KNOWLEDGE_ROCKSDB_MAX_OPEN_FILES");
  if (raw_value == nullptr || std::string(raw_value).empty()) {
    return 1024;
  }
  try {
    const int value = std::stoi(raw_value);
    return value > 0 ? value : 1024;
  } catch (...) {
    return 1024;
  }
}

}  // namespace

RocksDbJsonRepository::RocksDbJsonRepository(std::filesystem::path store_path)
    : store_path_(std::move(store_path)) {}

RocksDbJsonRepository::~RocksDbJsonRepository() = default;

void RocksDbJsonRepository::Open() {
  std::filesystem::create_directories(store_path_);
  rocksdb::Options options;
  options.create_if_missing = true;
  options.max_open_files = ReadMaxOpenFiles();
  const auto processors = std::max(4U, std::thread::hardware_concurrency());
  options.max_background_jobs = static_cast<int>(std::clamp(processors / 4U, 4U, 16U));
  options.write_buffer_size = 128U * 1024U * 1024U;
  options.max_write_buffer_number = 4;
  options.min_write_buffer_number_to_merge = 2;
  options.target_file_size_base = 128U * 1024U * 1024U;
  options.max_bytes_for_level_base = 1024ULL * 1024ULL * 1024ULL;
  options.level0_file_num_compaction_trigger = 8;
  options.level0_slowdown_writes_trigger = 24;
  options.level0_stop_writes_trigger = 40;
  options.max_total_wal_size = 512ULL * 1024ULL * 1024ULL;
  options.bytes_per_sync = 2U * 1024U * 1024U;
  options.wal_bytes_per_sync = 1U * 1024U * 1024U;
  options.enable_pipelined_write = true;
  rocksdb::BlockBasedTableOptions table_options;
  table_options.block_cache = rocksdb::NewLRUCache(512U * 1024U * 1024U);
  table_options.filter_policy.reset(rocksdb::NewBloomFilterPolicy(10, false));
  table_options.cache_index_and_filter_blocks = true;
  table_options.pin_l0_filter_and_index_blocks_in_cache = true;
  options.table_factory.reset(rocksdb::NewBlockBasedTableFactory(table_options));
  CheckStatus(
      rocksdb::DB::Open(options, store_path_.string(), &db_),
      "open rocksdb knowledge store");
}

std::optional<std::string> RocksDbJsonRepository::GetRaw(const std::string& key) const {
  std::string value;
  const auto status = db_->Get(rocksdb::ReadOptions{}, key, &value);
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
  CheckStatus(db_->Put(rocksdb::WriteOptions{}, key, value), "rocksdb put " + key);
}

std::optional<nlohmann::json> RocksDbJsonRepository::GetJson(const std::string& key) const {
  const auto value = GetRaw(key);
  if (!value.has_value()) {
    return std::nullopt;
  }
  return ParseJsonOr(*value, nlohmann::json::object());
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
  CheckStatus(db_->Put(rocksdb::WriteOptions{}, key, value.dump()), "rocksdb put " + key);
}

void RocksDbJsonRepository::MergeJson(const std::string &key, const nlohmann::json &value) {
  CheckStatus(db_->Merge(rocksdb::WriteOptions{}, key, value.dump()), "rocksdb merge " + key);
}


void RocksDbJsonRepository::Write(
    rocksdb::WriteBatch& batch,
    const std::string& action) {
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

std::vector<std::pair<std::string, nlohmann::json>> RocksDbJsonRepository::ScanJson(
    const std::string& prefix) const {
  std::vector<std::pair<std::string, nlohmann::json>> rows;
  for (const auto& [key, value] : ScanRaw(prefix)) {
    rows.emplace_back(key, ParseJsonOr(value, nlohmann::json::object()));
  }
  return rows;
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

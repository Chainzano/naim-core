#include "naim/control/training/training_progress_store.h"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>

#include <rocksdb/cache.h>
#include <rocksdb/db.h>
#include <rocksdb/iterator.h>
#include <rocksdb/options.h>
#include <rocksdb/table.h>
#include <rocksdb/version.h>
#include <rocksdb/write_batch.h>

namespace naim::controller {
namespace {

constexpr std::string_view kLatestSequenceKey = "meta:latest_sequence";
constexpr std::string_view kLatestHeartbeatKey = "heartbeat:latest";

std::string EncodeSequence(std::uint64_t sequence) {
  std::ostringstream stream;
  stream << std::setw(20) << std::setfill('0') << sequence;
  return stream.str();
}

}  // namespace

TrainingProgressStore::TrainingProgressStore(std::filesystem::path store_path)
    : store_path_(std::move(store_path)) {}

TrainingProgressStore::~TrainingProgressStore() = default;

void TrainingProgressStore::Open() {
  struct CachedDatabase {
    std::shared_ptr<rocksdb::DB> db;
    std::shared_ptr<std::mutex> append_mutex;
  };
  static std::mutex cache_mutex;
  static std::map<std::string, CachedDatabase> cache;
  const std::scoped_lock lock(cache_mutex);
  const auto key =
      std::filesystem::absolute(store_path_).lexically_normal().string();
  if (const auto found = cache.find(key); found != cache.end()) {
    db_ = found->second.db;
    append_mutex_ = found->second.append_mutex;
    return;
  }
  // Evict only unused handles. Active requests keep their shared handle.
  if (cache.size() >= 16) {
    for (auto item = cache.begin(); item != cache.end();) {
      if (item->second.db.use_count() == 1)
        item = cache.erase(item);
      else
        ++item;
    }
  }
  std::filesystem::create_directories(store_path_);
  rocksdb::Options options;
  options.create_if_missing = true;
  options.max_open_files = 128;
  options.max_background_jobs = 1;
  options.write_buffer_size = 4U * 1024U * 1024U;
  options.max_write_buffer_number = 2;
  options.min_write_buffer_number_to_merge = 1;
  options.max_total_wal_size = 32U * 1024U * 1024U;
  options.keep_log_file_num = 3;
  options.max_log_file_size = 2U * 1024U * 1024U;
  options.log_file_time_to_roll = 24U * 60U * 60U;
  rocksdb::BlockBasedTableOptions table_options;
  table_options.block_cache = rocksdb::NewLRUCache(8U * 1024U * 1024U);
  table_options.cache_index_and_filter_blocks = true;
  options.table_factory.reset(rocksdb::NewBlockBasedTableFactory(table_options));
#if ROCKSDB_MAJOR >= 10
  std::unique_ptr<rocksdb::DB> database;
#else
  rocksdb::DB* database = nullptr;
#endif
  CheckStatus(
      rocksdb::DB::Open(options, store_path_.string(), &database),
      "open training progress store");
#if ROCKSDB_MAJOR >= 10
  db_ = std::move(database);
#else
  db_.reset(database);
#endif
  append_mutex_ = std::make_shared<std::mutex>();
  cache.emplace(key, CachedDatabase{db_, append_mutex_});
}

std::uint64_t TrainingProgressStore::Append(
    const std::string& kind,
    const nlohmann::json& payload) {
  const std::scoped_lock lock(*append_mutex_);
  std::string duplicate_key;
  if (payload.contains("source_offset") && payload.contains("attempt")) {
    duplicate_key = "seen:" + payload.at("attempt").dump() + ":" + kind + ":" +
                    payload.at("source_offset").dump();
    std::string stored;
    if (db_->Get(rocksdb::ReadOptions{}, duplicate_key, &stored).ok())
      return std::stoull(stored);
  }
  std::string latest_raw;
  const auto latest_status =
      db_->Get(rocksdb::ReadOptions{}, std::string(kLatestSequenceKey), &latest_raw);
  if (!latest_status.ok() && !latest_status.IsNotFound()) {
    CheckStatus(latest_status, "read latest training progress sequence");
  }
  std::uint64_t sequence = 1;
  if (!latest_raw.empty()) {
    sequence = static_cast<std::uint64_t>(std::stoull(latest_raw)) + 1;
  }

  nlohmann::json event = payload.is_object() ? payload : nlohmann::json{{"value", payload}};
  if (!event.contains("ts")) {
    event["ts"] = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
  }
  event["sequence"] = sequence;
  event["kind"] = kind;

  rocksdb::WriteBatch batch;
  batch.Put(SequenceKey(kind, sequence), event.dump());
  batch.Put(std::string(kLatestSequenceKey), std::to_string(sequence));
  if (!duplicate_key.empty())
    batch.Put(duplicate_key, std::to_string(sequence));
  if (kind == "heartbeat") {
    batch.Put(std::string(kLatestHeartbeatKey), event.dump());
  }
  CheckStatus(db_->Write(rocksdb::WriteOptions{}, &batch), "append training progress event");
  return sequence;
}

std::vector<TrainingProgressEvent> TrainingProgressStore::Read(
    const std::string& kind,
    std::uint64_t after_sequence,
    std::size_t limit) const {
  const std::size_t bounded_limit = std::clamp<std::size_t>(limit, 1, 1000);
  const std::string prefix = PrefixForKind(kind);
  const std::string start = SequenceKey(kind, after_sequence + 1);
  std::vector<TrainingProgressEvent> events;
  rocksdb::ReadOptions options;
  std::unique_ptr<rocksdb::Iterator> iterator(db_->NewIterator(options));
  for (iterator->Seek(start); iterator->Valid() && events.size() < bounded_limit;
       iterator->Next()) {
    const std::string key = iterator->key().ToString();
    if (key.rfind(prefix, 0) != 0) {
      break;
    }
    TrainingProgressEvent event;
    event.sequence = ParseSequence(key);
    event.kind = kind;
    event.payload = ParseJsonOrObject(iterator->value().ToString());
    events.push_back(std::move(event));
  }
  CheckStatus(iterator->status(), "read training progress events");
  return events;
}

std::vector<TrainingProgressEvent> TrainingProgressStore::Tail(
    const std::string& kind, std::size_t limit) const {
  const auto prefix = PrefixForKind(kind);
  std::vector<TrainingProgressEvent> events;
  std::unique_ptr<rocksdb::Iterator> it(db_->NewIterator(rocksdb::ReadOptions{}));
  it->SeekForPrev(prefix + "~");
  for (; it->Valid() && events.size() < std::clamp<std::size_t>(limit, 1, 1000); it->Prev()) {
    const auto key = it->key().ToString();
    if (!key.starts_with(prefix)) break;
    events.push_back({ParseSequence(key), kind, ParseJsonOrObject(it->value().ToString())});
  }
  CheckStatus(it->status(), "read latest training progress");
  std::reverse(events.begin(), events.end());
  return events;
}

std::vector<TrainingProgressEvent> TrainingProgressStore::Sample(
    const std::string& kind, std::size_t limit) const {
  limit = std::clamp<std::size_t>(limit, 2, 1000);
  const auto tail = Tail(kind, 1);
  if (tail.empty()) return {};
  const auto prefix = PrefixForKind(kind);
  std::unique_ptr<rocksdb::Iterator> it(db_->NewIterator(rocksdb::ReadOptions{}));
  it->Seek(prefix);
  if (!it->Valid() || !it->key().ToString().starts_with(prefix)) return {};
  const auto first = ParseSequence(it->key().ToString());
  const auto last = tail.back().sequence;
  std::vector<TrainingProgressEvent> events;
  for (std::size_t index = 0; index < limit; ++index) {
    const auto target = first + (last - first) * index / (limit - 1);
    it->Seek(SequenceKey(kind, target));
    if (!it->Valid() || !it->key().ToString().starts_with(prefix)) break;
    const auto sequence = ParseSequence(it->key().ToString());
    if (events.empty() || sequence != events.back().sequence)
      events.push_back({sequence, kind, ParseJsonOrObject(it->value().ToString())});
  }
  CheckStatus(it->status(), "sample full training history");
  if (events.empty() || events.back().sequence != last) events.push_back(tail.back());
  return events;
}

std::optional<nlohmann::json> TrainingProgressStore::LatestHeartbeat() const {
  std::string raw;
  const auto status = db_->Get(rocksdb::ReadOptions{}, std::string(kLatestHeartbeatKey), &raw);
  if (status.IsNotFound()) {
    return std::nullopt;
  }
  CheckStatus(status, "read latest training heartbeat");
  return ParseJsonOrObject(raw);
}

std::string TrainingProgressStore::SequenceKey(
    const std::string& kind,
    std::uint64_t sequence) {
  return PrefixForKind(kind) + EncodeSequence(sequence);
}

std::string TrainingProgressStore::PrefixForKind(const std::string& kind) {
  if (kind == "metric") {
    return "metrics:";
  }
  if (kind == "log") {
    return "logs:";
  }
  if (kind == "heartbeat") {
    return "heartbeats:";
  }
  return "events:";
}

std::uint64_t TrainingProgressStore::ParseSequence(const std::string& key) {
  const auto pos = key.rfind(':');
  if (pos == std::string::npos || pos + 1 >= key.size()) {
    return 0;
  }
  return static_cast<std::uint64_t>(std::stoull(key.substr(pos + 1)));
}

void TrainingProgressStore::CheckStatus(
    const rocksdb::Status& status,
    const std::string& action) {
  if (!status.ok()) {
    throw std::runtime_error(action + ": " + status.ToString());
  }
}

nlohmann::json TrainingProgressStore::ParseJsonOrObject(const std::string& text) {
  const auto parsed = nlohmann::json::parse(text, nullptr, false);
  return parsed.is_discarded() ? nlohmann::json::object() : parsed;
}

}  // namespace naim::controller

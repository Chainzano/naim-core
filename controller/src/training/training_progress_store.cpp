#include "training/training_progress_store.h"

#include <algorithm>
#include <iomanip>
#include <sstream>
#include <stdexcept>

#include <rocksdb/db.h>
#include <rocksdb/cache.h>
#include <rocksdb/iterator.h>
#include <rocksdb/options.h>
#include <rocksdb/table.h>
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
  CheckStatus(
      rocksdb::DB::Open(options, store_path_.string(), &db_),
      "open training progress store");
}

std::uint64_t TrainingProgressStore::Append(
    const std::string& kind,
    const nlohmann::json& payload) {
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
  event["sequence"] = sequence;
  event["kind"] = kind;

  rocksdb::WriteBatch batch;
  batch.Put(SequenceKey(kind, sequence), event.dump());
  batch.Put(std::string(kLatestSequenceKey), std::to_string(sequence));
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

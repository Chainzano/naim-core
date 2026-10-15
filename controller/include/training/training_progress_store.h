#pragma once

#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace rocksdb {
class DB;
class Status;
} // namespace rocksdb

namespace naim::controller {

struct TrainingProgressEvent {
  std::uint64_t sequence = 0;
  std::string kind;
  nlohmann::json payload = nlohmann::json::object();
};

class TrainingProgressStore final {
 public:
  explicit TrainingProgressStore(std::filesystem::path store_path);
  ~TrainingProgressStore();

  TrainingProgressStore(const TrainingProgressStore&) = delete;
  TrainingProgressStore& operator=(const TrainingProgressStore&) = delete;

  void Open();
  const std::filesystem::path& path() const { return store_path_; }

  std::uint64_t Append(const std::string& kind, const nlohmann::json& payload);
  std::vector<TrainingProgressEvent> Read(
      const std::string& kind,
      std::uint64_t after_sequence,
      std::size_t limit) const;
  std::vector<TrainingProgressEvent> Tail(const std::string& kind, std::size_t limit) const;
  std::vector<TrainingProgressEvent> Sample(const std::string& kind, std::size_t limit) const;
  std::optional<nlohmann::json> LatestHeartbeat() const;

 private:
  static std::string SequenceKey(const std::string& kind, std::uint64_t sequence);
  static std::string PrefixForKind(const std::string& kind);
  static std::uint64_t ParseSequence(const std::string& key);
  static void CheckStatus(const rocksdb::Status& status, const std::string& action);
  static nlohmann::json ParseJsonOrObject(const std::string& text);

  std::filesystem::path store_path_;
  std::shared_ptr<rocksdb::DB> db_;
  std::shared_ptr<std::mutex> append_mutex_;
};

}  // namespace naim::controller

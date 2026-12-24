#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace rocksdb {
class ColumnFamilyHandle;
class DB;
class Status;
class WriteBatch;
class WriteBatchBase;
class WriteBatchWithIndex;
class Snapshot;
class Iterator;
}

namespace naim::knowledge_runtime {

class RocksDbJsonRepository final {
 public:
  explicit RocksDbJsonRepository(std::filesystem::path store_path, bool read_only = false);
  ~RocksDbJsonRepository();

  RocksDbJsonRepository(const RocksDbJsonRepository&) = delete;
  RocksDbJsonRepository& operator=(const RocksDbJsonRepository&) = delete;

  class ReadView final {
   public:
     explicit ReadView(rocksdb::DB *db, rocksdb::ColumnFamilyHandle *index);
     ~ReadView();
     ReadView(const ReadView &) = delete;
     ReadView &operator=(const ReadView &) = delete;
     std::optional<std::string> GetRaw(const std::string &key) const;
     std::optional<nlohmann::json> GetJson(const std::string &key) const;
     std::vector<std::pair<std::string, nlohmann::json>>
     ScanJsonPage(const std::string &prefix, const std::string &after,
                  std::size_t limit) const;
     std::optional<nlohmann::json> GetIndexJson(const std::string &key) const;
     std::vector<std::pair<std::string, nlohmann::json>>
     ScanIndexJsonPage(const std::string &prefix, const std::string &after,
                       std::size_t limit) const;

   private:
    rocksdb::DB* db_;
    const rocksdb::Snapshot* snapshot_;
    // Each view belongs to one request. Reuse its iterator for adjacency seeks.
    mutable std::unique_ptr<rocksdb::Iterator> iterator_;
    rocksdb::ColumnFamilyHandle *index_;
    mutable std::unique_ptr<rocksdb::Iterator> index_iterator_;
  };
  std::unique_ptr<ReadView> CreateReadView() const;
  void Open();
  const std::filesystem::path& path() const { return store_path_; }
  nlohmann::json StorageMetrics() const;
  nlohmann::json CompactStorage(bool force = false);
  std::optional<std::string> GetRaw(const std::string& key,
      rocksdb::WriteBatchWithIndex* pending = nullptr) const;
  std::vector<std::optional<std::string>> MultiGetRaw(
      const std::vector<std::string>& keys) const;
  void PutRaw(const std::string& key, const std::string& value);
  std::optional<nlohmann::json> GetJson(const std::string& key,
      rocksdb::WriteBatchWithIndex* pending = nullptr) const;
  std::optional<nlohmann::json> GetIndexJson(const std::string& key,
      rocksdb::WriteBatchWithIndex& pending) const;
  std::vector<std::optional<nlohmann::json>> MultiGetJson(
      const std::vector<std::string>& keys) const;
  void PutJson(const std::string& key, const nlohmann::json& value);
  void MergeJson(const std::string& key, const nlohmann::json& value);
  void Write(rocksdb::WriteBatch& batch, const std::string& action);
  std::vector<std::string> ScanKeys(
      const std::string& prefix,
      std::size_t limit) const;
  std::vector<std::pair<std::string, std::string>> ScanRaw(const std::string& prefix) const;
  std::vector<std::pair<std::string, std::string>> ScanRawPage(
      const std::string& prefix,
      const std::string& start_after,
      std::size_t limit) const;
  std::vector<std::pair<std::string, nlohmann::json>> ScanJson(const std::string& prefix) const;
  std::vector<std::pair<std::string, nlohmann::json>> ScanJsonPage(
      const std::string& prefix,
      const std::string& start_after,
      std::size_t limit) const;
  std::vector<std::string> ScanRetrievalKeys(
      const std::string& prefix,
      std::size_t limit) const;
  void PutRetrieval(
      rocksdb::WriteBatchBase& batch,
      const std::string& key,
      const std::string& value) const;
  void DeleteRetrieval(
      rocksdb::WriteBatchBase& batch,
      const std::string& key) const;
  void PutIndex(rocksdb::WriteBatchBase &batch, const std::string &key,
                const nlohmann::json &value) const;
  void DeleteIndex(rocksdb::WriteBatchBase &batch, const std::string &key) const;

private:
  void RequireWritable() const;
  static void CheckStatus(const rocksdb::Status& status, const std::string& action);
  static nlohmann::json ParseJsonOr(const std::string& text, nlohmann::json fallback);
  static bool HasPrefix(const std::string& value, const std::string& prefix);

  std::filesystem::path store_path_;
  bool read_only_ = false;
  std::unique_ptr<rocksdb::DB> db_;
  std::vector<rocksdb::ColumnFamilyHandle*> column_family_handles_;
  rocksdb::ColumnFamilyHandle* retrieval_column_family_ = nullptr;
  rocksdb::ColumnFamilyHandle *index_column_family_ = nullptr;
  std::uint64_t configured_block_cache_bytes_ = 0;
  std::uint64_t configured_write_buffer_bytes_ = 0;
  std::uint64_t configured_wal_limit_bytes_ = 0;
  std::mutex maintenance_mutex_;
};

}  // namespace naim::knowledge_runtime

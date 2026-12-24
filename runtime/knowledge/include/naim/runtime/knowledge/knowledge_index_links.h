#pragma once

#include "naim/runtime/knowledge/rocksdb_json_repository.h"
#include <atomic>
#include <filesystem>
#include <mutex>
#include <thread>

namespace rocksdb {
class WriteBatchBase;
class WriteBatchWithIndex;
}

namespace naim::knowledge_runtime {

// Secondary data only. Never appends canonical events or rewrites blocks.
class KnowledgeIndexLinks final {
public:
  class View final {
  public:
    View(const KnowledgeIndexLinks &owner,
         const RocksDbJsonRepository::ReadView &primary);
    nlohmann::json Status() const;
    std::vector<nlohmann::json> Neighbors(const nlohmann::json &block,
                                          std::size_t &remaining_reads,
                                          bool &complete) const;

  private:
    nlohmann::json Resolve(const nlohmann::json &entry) const;
    const RocksDbJsonRepository::ReadView &primary_;
    std::unique_ptr<RocksDbJsonRepository::ReadView> cache_;
    const RocksDbJsonRepository::ReadView *index_;
    nlohmann::json metadata_;
    std::string generation_;
    bool failed_;
  };

  KnowledgeIndexLinks(RocksDbJsonRepository &primary,
                      std::recursive_mutex &mutation, bool read_only,
                      const std::filesystem::path &cache_path);
  ~KnowledgeIndexLinks();
  void Start();
  void UpdateSource(rocksdb::WriteBatchBase &batch, const nlohmann::json &block,
                    rocksdb::WriteBatchWithIndex* pending = nullptr);
  void RemoveSource(rocksdb::WriteBatchBase &batch, const nlohmann::json &block);
  nlohmann::json Status() const;

private:
  bool BuildPage();
  void PutSource(rocksdb::WriteBatchBase &batch, const nlohmann::json &block,
                 const std::string &generation,
                 rocksdb::WriteBatchWithIndex* pending = nullptr);
  void EraseSource(rocksdb::WriteBatchBase &batch, const nlohmann::json &previous,
                   const std::string &generation);
  RocksDbJsonRepository &primary_;
  std::recursive_mutex &mutation_;
  bool read_only_;
  std::filesystem::path cache_path_;
  std::unique_ptr<RocksDbJsonRepository> cache_;
  RocksDbJsonRepository *index_ = nullptr;
  std::jthread worker_;
  std::atomic_bool failed_ = false;
};

} // namespace naim::knowledge_runtime

#pragma once

#include <filesystem>
#include <mutex>
#include <string>
#include <nlohmann/json.hpp>
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Metadata is durable. At most one bounded chunk per active upload is staged
// outside SQLite until the storage worker acknowledges its durable write.
class TrainingUploads {
 public:
  TrainingUploads(ControllerStore& store, const std::string& db_path);
  nlohmann::json List(long long owner, bool admin) const;
  nlohmann::json Create(long long owner, const nlohmann::json& input);
  nlohmann::json Read(long long owner, bool admin, const std::string& id) const;
  nlohmann::json Command(long long owner, bool admin, const std::string& id,
                         const std::string& action, const nlohmann::json& input);
  nlohmann::json Exchange(const std::string& node, const nlohmann::json& input);

 private:
  nlohmann::json& Find(const std::string& id);
  const nlohmann::json& Find(const std::string& id) const;
  void CheckOwner(const nlohmann::json& upload, long long owner, bool admin) const;
  void Save();
  void Queue(nlohmann::json& upload);
  void DropChunk(nlohmann::json& upload);
  std::filesystem::path ChunkPath(const std::string& id) const;
  static std::mutex& Mutex();
  std::unique_lock<std::mutex> guard_;
  ControllerStore& store_;
  std::filesystem::path root_;
  nlohmann::json uploads_;
};

}  // namespace naim::controller

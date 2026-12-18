#pragma once

#include <optional>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "naim/state/sqlite_store.h"

namespace naim {

class ModelTrainingRepository final {
 public:
  explicit ModelTrainingRepository(sqlite3* db);

  void UpsertModelTrainingRun(const ModelTrainingRunRecord &run);
  std::optional<ModelTrainingRunRecord>
  LoadModelTrainingRun(const std::string &id) const;
  std::vector<ModelTrainingRunRecord>
  LoadModelTrainingRuns(bool pending_workflows_only = false) const;
  std::vector<ModelTrainingRunRecord> LoadModelTrainingRunSummaries() const;
  std::vector<ModelTrainingRunRecord> LoadPendingTrainingStoragePins() const;
  void UpsertModelTrainingJob(const ModelTrainingJobRecord& job);
  std::optional<ModelTrainingJobRecord> LoadModelTrainingJob(
      const std::string& job_id) const;
  std::vector<ModelTrainingJobRecord> LoadModelTrainingJobs(
      const std::optional<std::string>& status = std::nullopt) const;
  bool DeleteModelTrainingJob(const std::string& job_id);
  void SaveModelTrainingJobOwner(const std::string& job_id, int owner_user_id);
  int LoadModelTrainingJobOwner(const std::string& job_id) const;

 private:
  static ModelTrainingJobRecord ReadModelTrainingJob(sqlite3_stmt* statement);

  sqlite3* db_ = nullptr;
};

}  // namespace naim

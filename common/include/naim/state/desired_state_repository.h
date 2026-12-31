#pragma once

#include <optional>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "naim/state/models.h"

namespace naim {

// An embedded runtime already has a resolved instance plan. Store that plan
// without projecting it to v2 and generating additional controller services.
enum class DesiredStateStorageFormat { V2, ResolvedRuntime };

class DesiredStateRepository final {
 public:
  explicit DesiredStateRepository(sqlite3* db);

  // The caller has a StoreTransaction.
  void ReplaceDesiredState(const DesiredState& state, int generation,
                           int rebalance_iteration,
                           DesiredStateStorageFormat format = DesiredStateStorageFormat::V2);
  std::optional<DesiredState> LoadDesiredState() const;
  std::optional<DesiredState> LoadDesiredState(const std::string& plane_name) const;
  std::vector<DesiredState> LoadDesiredStates() const;
  std::optional<int> LoadDesiredGeneration() const;
  std::optional<int> LoadDesiredGeneration(const std::string& plane_name) const;
  std::optional<int> LoadRebalanceIteration() const;
  std::optional<int> LoadRebalanceIteration(const std::string& plane_name) const;

 private:
  sqlite3* db_ = nullptr;
};

}  // namespace naim

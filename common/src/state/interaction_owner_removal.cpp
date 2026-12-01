#include "naim/state/interaction_owner_removal.h"

#include <stdexcept>

#include "naim/state/interaction_repository.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {

InteractionOwnerRemoval::InteractionOwnerRemoval(
    sqlite3* db,
    const std::string& plane_name,
    const std::string& owner_kind,
    const std::optional<int>& owner_user_id,
    int expected_sessions)
    : db_(db) {
  sqlite_store_support::Exec(db_, "BEGIN IMMEDIATE TRANSACTION;");
  active_ = true;
  try {
    InteractionRepository repository(db_);
    counts_ = repository.CountInteractionDataForOwner(
        plane_name, owner_kind, owner_user_id);
    if (counts_.sessions != expected_sessions) {
      throw std::runtime_error(
          "expected " + std::to_string(expected_sessions) + " sessions, found " +
          std::to_string(counts_.sessions) + "; nothing was deleted");
    }
    sessions_ = repository.LoadInteractionArchivePathsForOwner(
        plane_name, owner_kind, owner_user_id);
    repository.DeleteInteractionSessionsForOwner(plane_name, owner_kind, owner_user_id);
  } catch (...) {
    Rollback();
    throw;
  }
}

InteractionOwnerRemoval::~InteractionOwnerRemoval() {
  Rollback();
}

const InteractionOwnerDataCounts& InteractionOwnerRemoval::counts() const {
  return counts_;
}

const std::vector<InteractionSessionArchivePaths>& InteractionOwnerRemoval::sessions() const {
  return sessions_;
}

void InteractionOwnerRemoval::Commit() {
  if (!active_) {
    throw std::logic_error("the removal is not active");
  }
  sqlite_store_support::Exec(db_, "COMMIT;");
  active_ = false;
}

void InteractionOwnerRemoval::Rollback() noexcept {
  if (!active_) return;
  active_ = false;
  // Keep the first error. If this fails, SQLite rolls back when the store closes.
  sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
}

}  // namespace naim

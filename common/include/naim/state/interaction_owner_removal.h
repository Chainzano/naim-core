#pragma once

#include <optional>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "naim/state/sqlite_store.h"

namespace naim {

// One transaction that deletes all sessions of one owner in one plane, with
// their messages, summaries and archive records. The constructor throws and
// changes nothing if the number of sessions is not expected_sessions. Without
// Commit, the destructor restores the records.
class InteractionOwnerRemoval final {
 public:
  InteractionOwnerRemoval(
      sqlite3* db,
      const std::string& plane_name,
      const std::string& owner_kind,
      const std::optional<int>& owner_user_id,
      int expected_sessions);
  ~InteractionOwnerRemoval();

  InteractionOwnerRemoval(const InteractionOwnerRemoval&) = delete;
  InteractionOwnerRemoval& operator=(const InteractionOwnerRemoval&) = delete;

  const InteractionOwnerDataCounts& counts() const;
  // Contains each deleted session, also if it has no recorded archive path.
  const std::vector<InteractionSessionArchivePaths>& sessions() const;

  void Commit();

 private:
  void Rollback() noexcept;

  sqlite3* db_;
  bool active_ = false;
  InteractionOwnerDataCounts counts_;
  std::vector<InteractionSessionArchivePaths> sessions_;
};

}  // namespace naim

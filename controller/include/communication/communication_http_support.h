#pragma once

#include "naim/runtime/runtime_status.h"
#include "naim/state/sqlite_store.h"

class CommunicationHttpSupport final {
public:
  explicit CommunicationHttpSupport();

  naim::HostTotalTelemetryFrame BuildTotalWorkload() const;

  std::optional<naim::UserRecord> PrepareUserToMove(const std::string& db_path,
                                     const std::string& username) const;

  void ShareUser(const std::string& db_path,
                 const std::string& username) const;
};

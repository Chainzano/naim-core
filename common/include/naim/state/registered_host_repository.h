#pragma once

#include <optional>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "naim/state/sqlite_store.h"

namespace naim {

class RegisteredHostRepository final {
 public:
  explicit RegisteredHostRepository(sqlite3* db);

  void UpsertRegisteredHost(const RegisteredHostRecord& host);
  bool ConsumeHostSessionNonce(
      const std::string& node_name,
      const std::string& nonce,
      const std::string& expires_at);
  std::optional<RegisteredHostRecord> LoadRegisteredHost(const std::string& node_name) const;
  std::vector<RegisteredHostRecord> LoadRegisteredHosts(
      const std::optional<std::string>& node_name = std::nullopt) const;
  // The upsert keeps the pool; only this method changes it.
  bool UpdateRegisteredHostPool(const std::string& node_name, const std::string& pool);

 private:
  sqlite3* db_ = nullptr;
};

}  // namespace naim

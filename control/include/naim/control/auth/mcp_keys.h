#pragma once

#include <cstdint>
#include <memory>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <stdexcept>
#include <string>

namespace naim::controller {
class McpKeyAuthenticationError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};
// The Controller is the authority for MCP identity, policy and GPU allowance.
void EnsureMcpSchema(sqlite3 *db);
void CheckMcpGpuReservation(sqlite3 *db, const std::string &run_id,
                            std::int64_t additional_gpu_ms);
class McpKeys {
public:
  explicit McpKeys(const std::string &database);
  nlohmann::json List(int owner, bool all = false);
  nlohmann::json Read(const std::string &id);
  nlohmann::json Issue(int owner, const nlohmann::json &input);
  nlohmann::json Update(const std::string &id, const nlohmann::json &input);
  nlohmann::json Rotate(const std::string &id);
  nlohmann::json Authenticate(const std::string &secret);
  void Audit(const std::string &key_id, const std::string &operation,
             const std::string &object, int status);
  nlohmann::json AuditList(const std::string &id, int limit = 50);
  nlohmann::json ClaimRequest(const std::string &key, const std::string &id,
                              const std::string &fingerprint);
  void FinishRequest(const std::string &key, const std::string &id,
                     const nlohmann::json &response);
  // Removes a pending claim whose change failed without a result, so the
  // same request_id can run the change again.
  void ReleaseRequest(const std::string &key, const std::string &id);
  void OwnDraft(const std::string &id, const std::string &key, int owner);
  bool OwnsDraft(const std::string &id, int owner);
  bool CanTrainRun(const std::string &run_id);
  static nlohmann::json Modules();
  static bool Allows(const nlohmann::json &key, const std::string &module,
                     bool manage);

private:
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr,
                                                         sqlite3_close};
  nlohmann::json Usage(const std::string &id);
};
} // namespace naim::controller

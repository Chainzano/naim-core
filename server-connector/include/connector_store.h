#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <sqlite3.h>

namespace naim::connector_server {

// A single node the connector has worked with, plus the latest "actual"
// information (telemetry) that node most recently reported.
struct ConnectorNodeRecord {
  std::string node_name;
  std::string access_token;
  int ping = 0;
  double total_load = 0.0;
  std::string state;  // unknown/free/overload/paired/offline
  std::string status_json;  // last reported telemetry {cpu,gpu,disk,min,max}
  std::string first_seen_at;
  std::string last_seen_at;
  std::string updated_at;
};

// A pair the connector established between an overloaded node and a free node,
// kept with its full lifecycle (active -> broken).
struct ConnectorPairRecord {
  int id = 0;
  std::string overload_node;
  std::string free_node;
  std::string status;  // active/broken
  std::string established_at;
  std::string broken_at;
};

// One reported status sample (the "actual" info a node sent), kept in history.
struct ConnectorStatusRecord {
  int id = 0;
  std::string node_name;
  int ping = 0;
  double total_load = 0.0;
  std::string status_json;
  std::string created_at;
};

/**
 * @brief Persistent (SQLite) store for the connector server, following the same
 * pattern as the controller's ControllerStore.
 *
 * Persists three categories of data:
 *   1. every node it has worked with (+ the latest reported telemetry);
 *   2. every pair it made (with an active/broken lifecycle);
 *   3. a per-node capped history of the status samples nodes report.
 *
 * When constructed with an empty db path the store is disabled: every operation
 * becomes a no-op so callers share a single code path with persistence switched
 * on purely by configuration (see ConnectorRuntimeConfig::db_path).
 */
class ConnectorStore {
 public:
  explicit ConnectorStore(std::string db_path, int status_history_limit = 5000);
  ~ConnectorStore();

  ConnectorStore(const ConnectorStore&) = delete;
  ConnectorStore& operator=(const ConnectorStore&) = delete;

  // Creates the schema. No-op when persistence is disabled.
  void Initialize();

  bool enabled() const { return enabled_; }

  // Node records: the latest "actual" info per node.
  void UpsertNode(const ConnectorNodeRecord& node);
  // Update only the state column (preserving the node's metrics/telemetry).
  void SetNodeState(const std::string& node_name, const std::string& state);
  std::optional<ConnectorNodeRecord> LoadNode(const std::string& node_name) const;
  std::vector<ConnectorNodeRecord> LoadNodes() const;

  // Pair records (lifecycle).
  // InsertPair returns the new pair_id (> 0) or -1 when disabled.
  int InsertPair(const std::string& overload_node, const std::string& free_node);
  // Marks the active pair between the two nodes broken (either orientation);
  // returns the number of rows updated.
  int MarkPairBroken(const std::string& node_a, const std::string& node_b);
  std::vector<ConnectorPairRecord> LoadPairs(
      const std::optional<std::string>& status = std::nullopt) const;

  // Status history (capped per node to status_history_limit).
  void AppendNodeStatus(const std::string& node_name, int ping, double total_load,
                        const std::string& status_json);
  std::vector<ConnectorStatusRecord> LoadNodeStatus(const std::string& node_name) const;

  const std::string& db_path() const { return db_path_; }

 private:
  std::string db_path_;
  sqlite3* db_ = nullptr;
  bool enabled_ = false;
  int status_history_limit_ = 5000;
};

}  // namespace naim::connector_server

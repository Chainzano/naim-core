#include "naim/control/knowledge/knowledge_vault_service_repository.h"

#include <memory>
#include <stdexcept>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/store_transaction.h"

namespace naim::controller {

namespace {

constexpr int kSqliteBusyTimeoutMs = 10000;

using SqliteConnection = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

SqliteConnection OpenDatabase(const std::string& db_path, bool create = true) {
  sqlite3* raw_db = nullptr;
  if (sqlite3_open_v2(
          db_path.c_str(),
          &raw_db,
          SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | (create ? SQLITE_OPEN_CREATE : 0),
          nullptr) != SQLITE_OK) {
    const std::string message = raw_db == nullptr ? "unknown" : sqlite3_errmsg(raw_db);
    if (raw_db != nullptr) {
      sqlite3_close(raw_db);
    }
    throw std::runtime_error("failed to open controller db: " + message);
  }
  SqliteConnection db(raw_db, &sqlite3_close);
  if (sqlite3_busy_timeout(db.get(), kSqliteBusyTimeoutMs) != SQLITE_OK) {
    throw std::runtime_error(
        "failed to configure controller db busy timeout: " +
        std::string(sqlite3_errmsg(db.get())));
  }
  return db;
}

}  // namespace

ServiceResult KnowledgeVaultServiceRepository::UnregisterExternalService(
    const std::string& db_path,
    const std::string& service_id,
    const std::string& assignment_plane,
    const std::optional<UnregisterConfirmation>& confirmation) const {
  if (service_id == "kv_default") {
    return {ServiceOutcome::Conflict, {{"error", "knowledge_vault_default_service"}}};
  }

  auto db = OpenDatabase(db_path, false);
  naim::StoreTransaction transaction(db.get());

  std::string node_name;
  std::string updated_at;
  {
    naim::SqliteStatement service(db.get(), R"SQL(
      SELECT node_name, updated_at, desired_state_json, latest_event_sequence, head_event_hash
        FROM knowledge_vault_services WHERE service_id = ?1
    )SQL");
    service.BindText(1, service_id);
    if (!service.StepRow()) {
      return {ServiceOutcome::NotFound, {{"error", "knowledge_vault_service_not_found"}}};
    }
    node_name = ToText(service.raw(), 0);
    updated_at = ToText(service.raw(), 1);
    if (confirmation &&
        (node_name != confirmation->node_name || updated_at != confirmation->updated_at)) {
      return {ServiceOutcome::Conflict, {{"error", "knowledge_vault_registration_changed"}}};
    }
    const auto desired = nlohmann::json::parse(ToText(service.raw(), 2), nullptr, false);
    if (!desired.is_object() || !desired.contains("placement_mode") ||
        desired["placement_mode"] != "external" || desired.value("read_only", false)) {
      return {ServiceOutcome::Conflict, {{"error", "knowledge_vault_not_external"}}};
    }
    if (sqlite3_column_int64(service.raw(), 3) != 0 || !ToText(service.raw(), 4).empty()) {
      return {ServiceOutcome::Conflict, {{"error", "knowledge_vault_has_recorded_events"}}};
    }
  }

  {
    naim::SqliteStatement dependencies(db.get(), R"SQL(
      SELECT CASE
        WHEN EXISTS (SELECT 1 FROM registered_hosts
                       WHERE node_name = ?2 AND registration_state = 'registered')
          THEN 'knowledge_vault_host_registered'
        WHEN EXISTS (SELECT 1 FROM planes
                       WHERE json_extract(NULLIF(desired_state_json, ''), '$.knowledge.service_id') = ?1)
          THEN 'knowledge_vault_has_plane_references'
        WHEN EXISTS (SELECT 1 FROM knowledge_vault_candidates WHERE service_id = ?1)
          THEN 'knowledge_vault_has_candidates'
        WHEN EXISTS (SELECT 1 FROM knowledge_replica_merge_schedules WHERE service_id = ?1)
          THEN 'knowledge_vault_has_merge_schedules'
        WHEN EXISTS (SELECT 1 FROM host_assignments
                       WHERE status IN ('held', 'pending', 'claimed')
                         AND (plane_name = ?3 OR substr(plane_name, 1, length(?4)) = ?4))
          THEN 'knowledge_vault_has_open_assignments'
        ELSE ''
      END
    )SQL");
    dependencies.BindText(1, service_id);
    dependencies.BindText(2, node_name);
    dependencies.BindText(3, assignment_plane);
    dependencies.BindText(4, "runtime-http-proxy:" + assignment_plane + ":");
    if (dependencies.StepRow()) {
      const auto error = ToText(dependencies.raw(), 0);
      if (!error.empty()) {
        return {ServiceOutcome::Conflict, {{"error", error}}};
      }
    }
  }

  if (!confirmation) {
    return {ServiceOutcome::Ok, {{"status", "eligible"}, {"service_id", service_id},
                                 {"node_name", node_name}, {"updated_at", updated_at}}};
  }

  naim::SqliteStatement remove(
      db.get(), "DELETE FROM knowledge_vault_services WHERE service_id = ?1;");
  remove.BindText(1, service_id);
  remove.StepDone();
  if (sqlite3_changes(db.get()) != 1) {
    return {ServiceOutcome::Conflict, {{"error", "knowledge_vault_registration_changed"}}};
  }
  transaction.Commit();
  return {ServiceOutcome::Ok, {{"status", "unregistered"}, {"service_id", service_id}}};
}

std::optional<KnowledgeVaultServiceRecord> KnowledgeVaultServiceRepository::LoadService(
    const std::string& db_path,
    const std::string& service_id) const {
  EnsureControllerSchema(db_path);
  auto db = OpenDatabase(db_path);

  KnowledgeVaultServiceRecord record;
  bool found = false;
  {
    naim::SqliteStatement statement(
        db.get(),
        "SELECT service_id, node_name, image, endpoint_host, endpoint_port, desired_state_json, "
        "status, status_message, schema_version, index_epoch, latest_event_sequence, "
        "lineage_id, head_event_hash, placement_generation, updated_at "
        "FROM knowledge_vault_services WHERE service_id = ?1;");
    statement.BindText(1, service_id);
    if (statement.StepRow()) {
      found = true;
      record.service_id = ToText(statement.raw(), 0);
      record.node_name = ToText(statement.raw(), 1);
      record.image = ToText(statement.raw(), 2);
      record.endpoint_host = ToText(statement.raw(), 3);
      record.endpoint_port = sqlite3_column_int(statement.raw(), 4);
      record.desired_state_json = ToText(statement.raw(), 5);
      record.status = ToText(statement.raw(), 6);
      record.status_message = ToText(statement.raw(), 7);
      record.schema_version = ToText(statement.raw(), 8);
      record.index_epoch = ToText(statement.raw(), 9);
      record.latest_event_sequence = sqlite3_column_int64(statement.raw(), 10);
      record.lineage_id = ToText(statement.raw(), 11);
      record.head_event_hash = ToText(statement.raw(), 12);
      record.placement_generation = sqlite3_column_int(statement.raw(), 13);
      record.updated_at = ToText(statement.raw(), 14);
    }
  }
  if (!found) {
    return std::nullopt;
  }
  return record;
}

std::vector<KnowledgeVaultServiceRecord> KnowledgeVaultServiceRepository::LoadServices(
    const std::string& db_path) const {
  EnsureControllerSchema(db_path);
  auto db = OpenDatabase(db_path);

  std::vector<KnowledgeVaultServiceRecord> records;
  {
    naim::SqliteStatement statement(
        db.get(),
        "SELECT service_id, node_name, image, endpoint_host, endpoint_port, desired_state_json, "
        "status, status_message, schema_version, index_epoch, latest_event_sequence, "
        "lineage_id, head_event_hash, placement_generation, updated_at "
        "FROM knowledge_vault_services ORDER BY service_id;");
    while (statement.StepRow()) {
      KnowledgeVaultServiceRecord record;
      record.service_id = ToText(statement.raw(), 0);
      record.node_name = ToText(statement.raw(), 1);
      record.image = ToText(statement.raw(), 2);
      record.endpoint_host = ToText(statement.raw(), 3);
      record.endpoint_port = sqlite3_column_int(statement.raw(), 4);
      record.desired_state_json = ToText(statement.raw(), 5);
      record.status = ToText(statement.raw(), 6);
      record.status_message = ToText(statement.raw(), 7);
      record.schema_version = ToText(statement.raw(), 8);
      record.index_epoch = ToText(statement.raw(), 9);
      record.latest_event_sequence = sqlite3_column_int64(statement.raw(), 10);
      record.lineage_id = ToText(statement.raw(), 11);
      record.head_event_hash = ToText(statement.raw(), 12);
      record.placement_generation = sqlite3_column_int(statement.raw(), 13);
      record.updated_at = ToText(statement.raw(), 14);
      records.push_back(std::move(record));
    }
  }
  return records;
}

void KnowledgeVaultServiceRepository::UpsertService(
    const std::string& db_path,
    const KnowledgeVaultServiceRecord& record) const {
  EnsureControllerSchema(db_path);
  auto db = OpenDatabase(db_path);
  {
    naim::SqliteStatement statement(
        db.get(),
        "INSERT INTO knowledge_vault_services(service_id, node_name, image, endpoint_host, "
        "endpoint_port, desired_state_json, status, status_message, schema_version, index_epoch, "
        "latest_event_sequence, lineage_id, head_event_hash, placement_generation, updated_at) "
        "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, CURRENT_TIMESTAMP) "
        "ON CONFLICT(service_id) DO UPDATE SET node_name=excluded.node_name, "
        "image=excluded.image, endpoint_host=excluded.endpoint_host, "
        "endpoint_port=excluded.endpoint_port, desired_state_json=excluded.desired_state_json, "
        "status=excluded.status, status_message=excluded.status_message, "
        "schema_version=excluded.schema_version, index_epoch=excluded.index_epoch, "
        "latest_event_sequence=excluded.latest_event_sequence, lineage_id=excluded.lineage_id, "
        "head_event_hash=excluded.head_event_hash, "
        "placement_generation=excluded.placement_generation, updated_at=CURRENT_TIMESTAMP;");
    statement.BindText(1, record.service_id);
    statement.BindText(2, record.node_name);
    statement.BindText(3, record.image);
    statement.BindText(4, record.endpoint_host);
    statement.BindInt(5, record.endpoint_port);
    statement.BindText(6, record.desired_state_json);
    statement.BindText(7, record.status);
    statement.BindText(8, record.status_message);
    statement.BindText(9, record.schema_version);
    statement.BindText(10, record.index_epoch);
    statement.BindInt64(11, record.latest_event_sequence);
    statement.BindText(12, record.lineage_id);
    statement.BindText(13, record.head_event_hash);
    statement.BindInt(14, record.placement_generation);
    statement.StepDone();
  }
}

bool KnowledgeVaultServiceRepository::UpdateServiceStatus(
    const std::string& db_path,
    const std::string& service_id,
    const nlohmann::json& status,
    int expected_placement_generation) const {
  EnsureControllerSchema(db_path);
  auto db = OpenDatabase(db_path);
  {
    naim::SqliteStatement statement(
        db.get(),
        "UPDATE knowledge_vault_services SET status=?2, status_message='', "
        "schema_version=COALESCE(?3,schema_version), "
        "index_epoch=COALESCE(?4,index_epoch), "
        "latest_event_sequence=COALESCE(?5,latest_event_sequence), "
        "lineage_id=COALESCE(?6,lineage_id), "
        "head_event_hash=COALESCE(?7,head_event_hash), "
        "updated_at=CURRENT_TIMESTAMP WHERE service_id=?1 "
        "AND (?8<0 OR placement_generation=?8);");
    statement.BindText(1, service_id);
    statement.BindText(2, status.value("status", std::string("ready")));
    statement.BindOptionalText(3, status.contains("schema_version")
                                      ? std::make_optional(status.at("schema_version").get<std::string>())
                                      : std::nullopt);
    statement.BindOptionalText(4, status.contains("index_epoch")
                                      ? std::make_optional(status.at("index_epoch").get<std::string>())
                                      : std::nullopt);
    statement.BindOptionalInt64(
        5, status.contains("latest_event_sequence")
               ? std::make_optional(status.at("latest_event_sequence").get<naim::knowledge::KnowledgeSequence>())
               : std::nullopt);
    statement.BindOptionalText(6, status.contains("lineage_id")
                                      ? std::make_optional(status.at("lineage_id").get<std::string>())
                                      : std::nullopt);
    statement.BindOptionalText(7, status.contains("head_event_hash")
                                      ? std::make_optional(status.at("head_event_hash").get<std::string>())
                                      : std::nullopt);
    statement.BindInt(8, expected_placement_generation);
    statement.StepDone();
  }
  return sqlite3_changes(db.get()) > 0;
}

bool KnowledgeVaultServiceRepository::MarkServiceUnavailable(
    const std::string& db_path,
    const std::string& service_id,
    const std::string& message,
    int expected_placement_generation) const {
  EnsureControllerSchema(db_path);
  auto db = OpenDatabase(db_path);
  naim::SqliteStatement statement(
      db.get(),
      "UPDATE knowledge_vault_services SET status='unavailable', status_message=?2, "
      "updated_at=CURRENT_TIMESTAMP WHERE service_id=?1 AND placement_generation=?3;");
  statement.BindText(1, service_id);
  statement.BindText(2, message);
  statement.BindInt(3, expected_placement_generation);
  statement.StepDone();
  return sqlite3_changes(db.get()) > 0;
}

void KnowledgeVaultServiceRepository::UpsertCandidate(
    const std::string& db_path,
    const std::string& service_id,
    const std::string& node_name,
    const nlohmann::json& status) const {
  EnsureControllerSchema(db_path);
  auto db = OpenDatabase(db_path);
  naim::SqliteStatement statement(
      db.get(),
      "INSERT INTO knowledge_vault_candidates(service_id,node_name,status_json,updated_at) "
      "VALUES(?1,?2,?3,CURRENT_TIMESTAMP) ON CONFLICT(service_id,node_name) DO UPDATE SET "
      "status_json=excluded.status_json,updated_at=CURRENT_TIMESTAMP;");
  statement.BindText(1, service_id);
  statement.BindText(2, node_name);
  statement.BindText(3, status.dump());
  statement.StepDone();
}

std::vector<nlohmann::json> KnowledgeVaultServiceRepository::LoadCandidates(
    const std::string& db_path,
    const std::string& service_id) const {
  EnsureControllerSchema(db_path);
  auto db = OpenDatabase(db_path);
  std::vector<nlohmann::json> result;
  naim::SqliteStatement statement(
      db.get(),
      "SELECT node_name,status_json,updated_at FROM knowledge_vault_candidates "
      "WHERE service_id=?1 ORDER BY node_name;");
  statement.BindText(1, service_id);
  while (statement.StepRow()) {
    auto status = nlohmann::json::parse(ToText(statement.raw(), 1), nullptr, false);
    if (!status.is_object()) status = nlohmann::json::object();
    status["service_id"] = service_id;
    status["node_name"] = ToText(statement.raw(), 0);
    status["reported_at"] = ToText(statement.raw(), 2);
    result.push_back(std::move(status));
  }
  return result;
}

std::string KnowledgeVaultServiceRepository::ToText(sqlite3_stmt* statement, int column) {
  const auto* text = sqlite3_column_text(statement, column);
  return text == nullptr ? std::string{} : reinterpret_cast<const char*>(text);
}

void KnowledgeVaultServiceRepository::EnsureControllerSchema(const std::string& db_path) {
  naim::ControllerStore store(db_path);
  store.Initialize();
}

}  // namespace naim::controller

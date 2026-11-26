#include "skills/skills_store.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <stdexcept>
#include <utility>

#include "naim/state/sqlite_statement.h"

namespace naim::skills {

namespace {

using nlohmann::json;
using naim::SqliteStatement;

// Format of the replica tables. An older replica is dropped: the next
// controller sync fills the new tables.
constexpr int kSchemaVersion = 2;

// The skill row with its current version. Columns:
// 0 id, 1 name, 2 group_path, 3 internal, 4 enabled, 5 current_version,
// 6 blocked_reason, 7 chain_json, 8 created_at, 9 updated_at, 10 kind,
// 11 usage, 12 match_terms_json.
constexpr const char* kSkillSelect =
    "SELECT s.id, s.name, s.group_path, s.internal, s.enabled, s.current_version, "
    "s.blocked_reason, s.chain_json, s.created_at, s.updated_at, v.kind, v.usage, "
    "v.match_terms_json "
    "FROM skills s "
    "LEFT JOIN skill_versions v ON v.skill_id = s.id AND v.version = s.current_version";

std::string ToColumnText(sqlite3_stmt* statement, int column_index) {
  const unsigned char* text = sqlite3_column_text(statement, column_index);
  return text == nullptr ? std::string{} : std::string(reinterpret_cast<const char*>(text));
}

void Exec(sqlite3* db, const std::string& sql) {
  char* error_message = nullptr;
  const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error_message);
  if (rc != SQLITE_OK) {
    const std::string message =
        error_message == nullptr ? "unknown sqlite exec error" : error_message;
    if (error_message != nullptr) {
      sqlite3_free(error_message);
    }
    throw std::runtime_error(message);
  }
}

json ParseJsonText(const std::string& raw, json fallback) {
  auto parsed = json::parse(raw.empty() ? fallback.dump() : raw, nullptr, false);
  if (parsed.is_discarded() || parsed.type() != fallback.type()) {
    return fallback;
  }
  return parsed;
}

std::string Trim(std::string value) {
  value.erase(value.begin(), std::find_if(value.begin(), value.end(), [](unsigned char ch) {
                return !std::isspace(ch);
              }));
  value.erase(std::find_if(value.rbegin(), value.rend(),
                           [](unsigned char ch) { return !std::isspace(ch); })
                  .base(),
              value.end());
  return value;
}

std::string TextField(const json& object, const char* key) {
  if (!object.contains(key) || !object.at(key).is_string()) {
    return {};
  }
  return object.at(key).get<std::string>();
}

int IntField(const json& object, const char* key) {
  if (!object.contains(key) || !object.at(key).is_number_integer()) {
    return 0;
  }
  return object.at(key).get<int>();
}

bool IsAvailableInstructions(const json& skill) {
  return skill.value("enabled", false) && skill.value("version", 0) > 0 &&
         skill.value("kind", std::string{}) == "instructions" &&
         skill.value("blocked_reason", std::string{}).empty();
}

}  // namespace

ApiError::ApiError(int status, std::string code, std::string message)
    : status_(status), code_(std::move(code)), message_(std::move(message)) {}

const char* ApiError::what() const noexcept {
  return message_.c_str();
}

int ApiError::status() const {
  return status_;
}

const std::string& ApiError::code() const {
  return code_;
}

const std::string& ApiError::message() const {
  return message_;
}

SkillsStore::SkillsStore(const std::filesystem::path& db_path) : db_path_(db_path) {
  std::filesystem::create_directories(db_path_.parent_path());
  if (sqlite3_open(db_path_.string().c_str(), &db_) != SQLITE_OK) {
    const std::string message = db_ == nullptr ? "unknown sqlite open error" : sqlite3_errmsg(db_);
    if (db_ != nullptr) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
    throw std::runtime_error("failed to open skills db: " + message);
  }
  sqlite3_busy_timeout(db_, 10000);
  Exec(db_, "PRAGMA foreign_keys = ON");
  Exec(db_, "PRAGMA journal_mode = WAL");
  InitializeSchema();
}

SkillsStore::~SkillsStore() {
  if (db_ != nullptr) {
    sqlite3_close(db_);
  }
}

void SkillsStore::InitializeSchema() {
  int schema_version = 0;
  {
    SqliteStatement statement(db_, "PRAGMA user_version");
    if (statement.StepRow()) {
      schema_version = sqlite3_column_int(statement.raw(), 0);
    }
  }
  if (schema_version < kSchemaVersion) {
    Exec(db_,
         "DROP TABLE IF EXISTS skill_links;"
         "DROP TABLE IF EXISTS skill_session_bindings;"
         "DROP TABLE IF EXISTS skill_packages;"
         "DROP TABLE IF EXISTS skill_versions;"
         "DROP TABLE IF EXISTS skills;");
  }
  Exec(
      db_,
      R"SQL(
        CREATE TABLE IF NOT EXISTS skills (
          id TEXT PRIMARY KEY,
          name TEXT NOT NULL,
          group_path TEXT NOT NULL DEFAULT '',
          internal INTEGER NOT NULL DEFAULT 0,
          enabled INTEGER NOT NULL DEFAULT 1,
          current_version INTEGER NOT NULL DEFAULT 0,
          blocked_reason TEXT NOT NULL DEFAULT '',
          chain_json TEXT NOT NULL DEFAULT '[]',
          created_at TEXT NOT NULL,
          updated_at TEXT NOT NULL
        );

        CREATE TABLE IF NOT EXISTS skill_versions (
          skill_id TEXT NOT NULL,
          version INTEGER NOT NULL,
          kind TEXT NOT NULL,
          usage TEXT NOT NULL,
          match_terms_json TEXT NOT NULL DEFAULT '[]',
          package_sha256 TEXT NOT NULL DEFAULT '',
          version_json TEXT NOT NULL,
          PRIMARY KEY (skill_id, version)
        );

        CREATE TABLE IF NOT EXISTS skill_packages (
          sha256 TEXT PRIMARY KEY,
          content TEXT NOT NULL
        );

        CREATE TABLE IF NOT EXISTS skill_session_bindings (
          skill_id TEXT NOT NULL,
          session_id TEXT NOT NULL,
          PRIMARY KEY (skill_id, session_id),
          FOREIGN KEY (skill_id) REFERENCES skills(id) ON DELETE CASCADE
        );

        CREATE TABLE IF NOT EXISTS skill_links (
          skill_id TEXT NOT NULL,
          link TEXT NOT NULL,
          PRIMARY KEY (skill_id, link),
          FOREIGN KEY (skill_id) REFERENCES skills(id) ON DELETE CASCADE
        );
      )SQL");
  Exec(db_, "PRAGMA user_version = " + std::to_string(kSchemaVersion));
}

std::string SkillsStore::UtcNow() {
  const std::time_t now = std::time(nullptr);
  std::tm utc{};
#if defined(_WIN32)
  gmtime_s(&utc, &now);
#else
  gmtime_r(&now, &utc);
#endif
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &utc);
  return buffer;
}

std::vector<std::string> SkillsStore::NormalizeStringList(
    const json& value,
    const std::string& field_name) {
  if (value.is_null()) {
    return {};
  }
  if (!value.is_array()) {
    throw ApiError(400, "invalid_request", field_name + " must be an array");
  }
  std::vector<std::string> result;
  for (const auto& item : value) {
    if (!item.is_string()) {
      throw ApiError(400, "invalid_request", field_name + " items must be strings");
    }
    std::string normalized = Trim(item.get<std::string>());
    if (normalized.empty()) {
      throw ApiError(400, "invalid_request", field_name + " items must not be empty");
    }
    if (std::find(result.begin(), result.end(), normalized) == result.end()) {
      result.push_back(std::move(normalized));
    }
  }
  return result;
}

json SkillsStore::SkillFromStatementLocked(sqlite3_stmt* statement) {
  const std::string skill_id = ToColumnText(statement, 0);
  json session_ids = json::array();
  {
    SqliteStatement select(
        db_,
        "SELECT session_id FROM skill_session_bindings WHERE skill_id = ? ORDER BY session_id");
    select.BindText(1, skill_id);
    while (select.StepRow()) {
      session_ids.push_back(ToColumnText(select.raw(), 0));
    }
  }
  json naim_links = json::array();
  {
    SqliteStatement select(db_, "SELECT link FROM skill_links WHERE skill_id = ? ORDER BY link");
    select.BindText(1, skill_id);
    while (select.StepRow()) {
      naim_links.push_back(ToColumnText(select.raw(), 0));
    }
  }
  const std::string kind = ToColumnText(statement, 10);
  return json{
      {"id", skill_id},
      {"name", ToColumnText(statement, 1)},
      {"group_path", ToColumnText(statement, 2)},
      {"internal", sqlite3_column_int(statement, 3) != 0},
      {"enabled", sqlite3_column_int(statement, 4) != 0},
      {"version", kind.empty() ? 0 : sqlite3_column_int(statement, 5)},
      {"blocked_reason", ToColumnText(statement, 6)},
      {"kind", kind},
      {"usage", ToColumnText(statement, 11)},
      {"match_terms", ParseJsonText(ToColumnText(statement, 12), json::array())},
      {"session_ids", std::move(session_ids)},
      {"naim_links", std::move(naim_links)},
      {"created_at", ToColumnText(statement, 8)},
      {"updated_at", ToColumnText(statement, 9)},
  };
}

std::optional<json> SkillsStore::FindSkillLocked(const std::string& skill_id) {
  SqliteStatement statement(db_, std::string(kSkillSelect) + " WHERE s.id = ?");
  statement.BindText(1, skill_id);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return SkillFromStatementLocked(statement.raw());
}

std::optional<json> SkillsStore::FindVersionLocked(const std::string& skill_id, int version) {
  SqliteStatement statement(
      db_, "SELECT version_json FROM skill_versions WHERE skill_id = ? AND version = ?");
  statement.BindText(1, skill_id);
  statement.BindInt(2, version);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ParseJsonText(ToColumnText(statement.raw(), 0), json::object());
}

nlohmann::json SkillsStore::ListSkills() {
  std::lock_guard<std::mutex> lock(mutex_);
  json items = json::array();
  SqliteStatement statement(db_, std::string(kSkillSelect) + " ORDER BY s.updated_at DESC, s.name ASC");
  while (statement.StepRow()) {
    items.push_back(SkillFromStatementLocked(statement.raw()));
  }
  return items;
}

nlohmann::json SkillsStore::GetSkill(const std::string& skill_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto skill = FindSkillLocked(skill_id);
  if (!skill.has_value()) {
    throw ApiError(404, "skill_not_found", "skill '" + skill_id + "' not found");
  }
  const int version = skill->at("version").get<int>();
  const auto current = version > 0 ? FindVersionLocked(skill_id, version) : std::nullopt;
  (*skill)["current"] = current.has_value() ? *current : json(nullptr);
  json chain = json::array();
  std::string chain_text;
  {
    SqliteStatement statement(db_, "SELECT chain_json FROM skills WHERE id = ?");
    statement.BindText(1, skill_id);
    if (statement.StepRow()) {
      chain_text = ToColumnText(statement.raw(), 0);
    }
  }
  for (const auto& ref : ParseJsonText(chain_text, json::array())) {
    if (!ref.is_object()) {
      continue;
    }
    const auto ancestor = FindVersionLocked(TextField(ref, "skillId"), IntField(ref, "version"));
    if (ancestor.has_value()) {
      chain.push_back(*ancestor);
    }
  }
  (*skill)["chain"] = std::move(chain);
  return *skill;
}

bool SkillsStore::HasPackage(const std::string& sha256) {
  std::lock_guard<std::mutex> lock(mutex_);
  SqliteStatement statement(db_, "SELECT 1 FROM skill_packages WHERE sha256 = ?");
  statement.BindText(1, sha256);
  return statement.StepRow();
}

void SkillsStore::SaveVersionLocked(const json& version) {
  if (!version.is_object()) {
    throw std::runtime_error("skill version must be an object");
  }
  const std::string skill_id = TextField(version, "skillId");
  const int number = IntField(version, "version");
  const std::string kind = TextField(version, "kind");
  if (skill_id.empty() || number <= 0 || kind.empty()) {
    throw std::runtime_error("skill version needs skillId, version and kind");
  }
  std::string package_sha256;
  if (version.contains("package") && version.at("package").is_object()) {
    package_sha256 = TextField(version.at("package"), "sha256");
  }
  const json match_terms = version.contains("matchTerms")
                               ? json(NormalizeStringList(version.at("matchTerms"), "matchTerms"))
                               : json::array();
  SqliteStatement statement(
      db_,
      "INSERT OR REPLACE INTO skill_versions(skill_id, version, kind, usage, match_terms_json, "
      "package_sha256, version_json) VALUES (?, ?, ?, ?, ?, ?, ?)");
  statement.BindText(1, skill_id);
  statement.BindInt(2, number);
  statement.BindText(3, kind);
  statement.BindText(4, TextField(version, "usage"));
  statement.BindText(5, match_terms.dump());
  statement.BindText(6, package_sha256);
  statement.BindText(7, version.dump());
  statement.StepDone();
}

void SkillsStore::SaveSkillLocked(const json& item) {
  const std::string skill_id = TextField(item, "id");
  if (skill_id.empty()) {
    throw std::runtime_error("skill item needs an id");
  }
  int current_version = 0;
  json chain_refs = json::array();
  if (item.contains("current") && item.at("current").is_object()) {
    SaveVersionLocked(item.at("current"));
    current_version = IntField(item.at("current"), "version");
    if (item.contains("chain") && item.at("chain").is_array()) {
      for (const auto& ancestor : item.at("chain")) {
        SaveVersionLocked(ancestor);
        chain_refs.push_back(json{{"skillId", TextField(ancestor, "skillId")},
                                  {"version", IntField(ancestor, "version")}});
      }
    }
  }
  const std::string now = UtcNow();
  const std::string created_at = TextField(item, "created_at");
  const std::string updated_at = TextField(item, "updated_at");
  {
    SqliteStatement statement(
        db_,
        "INSERT INTO skills(id, name, group_path, internal, enabled, current_version, "
        "blocked_reason, chain_json, created_at, updated_at) "
        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(id) DO UPDATE SET name = excluded.name, group_path = excluded.group_path, "
        "internal = excluded.internal, enabled = excluded.enabled, "
        "current_version = excluded.current_version, blocked_reason = excluded.blocked_reason, "
        "chain_json = excluded.chain_json, created_at = excluded.created_at, "
        "updated_at = excluded.updated_at");
    statement.BindText(1, skill_id);
    statement.BindText(2, TextField(item, "name"));
    statement.BindText(3, TextField(item, "group_path"));
    statement.BindInt(4, item.value("internal", false) ? 1 : 0);
    statement.BindInt(5, item.value("enabled", true) ? 1 : 0);
    statement.BindInt(6, current_version);
    statement.BindText(7, TextField(item, "blocked_reason"));
    statement.BindText(8, chain_refs.dump());
    statement.BindText(9, created_at.empty() ? now : created_at);
    statement.BindText(10, updated_at.empty() ? now : updated_at);
    statement.StepDone();
  }
  {
    SqliteStatement clear_sessions(db_, "DELETE FROM skill_session_bindings WHERE skill_id = ?");
    clear_sessions.BindText(1, skill_id);
    clear_sessions.StepDone();
  }
  {
    SqliteStatement clear_links(db_, "DELETE FROM skill_links WHERE skill_id = ?");
    clear_links.BindText(1, skill_id);
    clear_links.StepDone();
  }
  for (const auto& session_id :
       NormalizeStringList(item.value("session_ids", json::array()), "session_ids")) {
    SqliteStatement insert(
        db_, "INSERT INTO skill_session_bindings(skill_id, session_id) VALUES (?, ?)");
    insert.BindText(1, skill_id);
    insert.BindText(2, session_id);
    insert.StepDone();
  }
  for (const auto& link :
       NormalizeStringList(item.value("naim_links", json::array()), "naim_links")) {
    SqliteStatement insert(db_, "INSERT INTO skill_links(skill_id, link) VALUES (?, ?)");
    insert.BindText(1, skill_id);
    insert.BindText(2, link);
    insert.StepDone();
  }
}

void SkillsStore::ReplaceCatalog(const std::vector<json>& items,
                                 const std::map<std::string, std::string>& packages,
                                 const std::set<std::string>& keep_ids) {
  std::lock_guard<std::mutex> lock(mutex_);
  Exec(db_, "BEGIN IMMEDIATE TRANSACTION");
  try {
    for (const auto& [sha256, content] : packages) {
      SqliteStatement insert(
          db_, "INSERT OR IGNORE INTO skill_packages(sha256, content) VALUES (?, ?)");
      insert.BindText(1, sha256);
      insert.BindText(2, content);
      insert.StepDone();
    }

    std::set<std::string> retained = keep_ids;
    for (const auto& item : items) {
      SaveSkillLocked(item);
      retained.insert(TextField(item, "id"));
    }

    // Skills that are no longer attached to the plane.
    std::vector<std::string> removed;
    std::set<std::pair<std::string, int>> referenced;
    {
      SqliteStatement select(db_, "SELECT id, current_version, chain_json FROM skills");
      while (select.StepRow()) {
        const std::string skill_id = ToColumnText(select.raw(), 0);
        if (retained.count(skill_id) == 0) {
          removed.push_back(skill_id);
          continue;
        }
        referenced.insert({skill_id, sqlite3_column_int(select.raw(), 1)});
        for (const auto& ref : ParseJsonText(ToColumnText(select.raw(), 2), json::array())) {
          if (ref.is_object()) {
            referenced.insert({TextField(ref, "skillId"), IntField(ref, "version")});
          }
        }
      }
    }
    for (const auto& skill_id : removed) {
      SqliteStatement remove(db_, "DELETE FROM skills WHERE id = ?");
      remove.BindText(1, skill_id);
      remove.StepDone();
    }

    // Versions and packages that no retained skill uses.
    std::vector<std::pair<std::string, int>> unused_versions;
    {
      SqliteStatement select(db_, "SELECT skill_id, version FROM skill_versions");
      while (select.StepRow()) {
        std::pair<std::string, int> key{ToColumnText(select.raw(), 0),
                                        sqlite3_column_int(select.raw(), 1)};
        if (referenced.count(key) == 0) {
          unused_versions.push_back(std::move(key));
        }
      }
    }
    for (const auto& [skill_id, version] : unused_versions) {
      SqliteStatement remove(db_, "DELETE FROM skill_versions WHERE skill_id = ? AND version = ?");
      remove.BindText(1, skill_id);
      remove.BindInt(2, version);
      remove.StepDone();
    }
    Exec(db_,
         "DELETE FROM skill_packages WHERE sha256 NOT IN "
         "(SELECT package_sha256 FROM skill_versions WHERE package_sha256 <> '')");
    Exec(db_, "COMMIT");
  } catch (...) {
    Exec(db_, "ROLLBACK");
    throw;
  }
}

nlohmann::json SkillsStore::ResolveSkills(const json& payload) {
  if (!payload.is_object()) {
    throw ApiError(400, "invalid_request", "request body must be a JSON object");
  }
  std::optional<std::string> session_id;
  if (payload.contains("session_id") && !payload.at("session_id").is_null()) {
    if (!payload.at("session_id").is_string()) {
      throw ApiError(400, "invalid_request", "session_id must be a non-empty string");
    }
    const std::string raw = payload.at("session_id").get<std::string>();
    if (raw.empty()) {
      throw ApiError(400, "invalid_request", "session_id must be a non-empty string");
    }
    session_id = raw;
  }
  const std::vector<std::string> skill_ids =
      NormalizeStringList(payload.value("skill_ids", json::array()), "skill_ids");

  json resolved = json::array();
  std::set<std::string> seen;
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& skill_id : skill_ids) {
    const auto skill = FindSkillLocked(skill_id);
    if (!skill.has_value() || !skill->value("enabled", false)) {
      throw ApiError(
          400,
          "invalid_skill_reference",
          "skill '" + skill_id + "' does not exist or is disabled");
    }
    seen.insert(skill_id);
    // Program skills and unavailable versions are not prompt text.
    if (!IsAvailableInstructions(*skill)) {
      continue;
    }
    json item = *skill;
    item["source"] = "explicit";
    resolved.push_back(std::move(item));
  }

  if (session_id.has_value()) {
    SqliteStatement statement(
        db_,
        std::string(kSkillSelect) +
            " JOIN skill_session_bindings ss ON ss.skill_id = s.id "
            "WHERE ss.session_id = ? AND s.enabled = 1 "
            "ORDER BY s.updated_at DESC, s.name ASC");
    statement.BindText(1, *session_id);
    while (statement.StepRow()) {
      const std::string found_id = ToColumnText(statement.raw(), 0);
      if (!seen.insert(found_id).second) {
        continue;
      }
      json item = SkillFromStatementLocked(statement.raw());
      if (!IsAvailableInstructions(item)) {
        continue;
      }
      item["source"] = "session";
      resolved.push_back(std::move(item));
    }
  }

  return json{
      {"skills", std::move(resolved)},
      {"skills_session_id", session_id.has_value() ? json(*session_id) : json(nullptr)},
  };
}

}  // namespace naim::skills

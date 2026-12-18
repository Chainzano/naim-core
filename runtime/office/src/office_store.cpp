#include "naim/runtime/office/office_store.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <map>
#include <random>
#include <set>
#include <stdexcept>
#include <system_error>
#include <type_traits>

#include "naim/runtime/office/office_reflection_catalog.h"
#include "naim/runtime/office/office_text.h"

namespace naim::office {

namespace {

using nlohmann::json;
using V = OfficeDatabase::Value;

constexpr std::int64_t kEventsKept = 20000;
// An agent with the profile of its `office.agents` entry.
constexpr const char* kAgentSelect =
    "SELECT a.*, p.profile_json, p.state AS profile_state, p.text AS profile_text, "
    "p.source AS profile_source, p.overrides_json "
    "FROM agents a LEFT JOIN profiles p ON p.slot = a.slot";
constexpr std::int64_t kEndedAppTaskKeepMs = 24LL * 60 * 60 * 1000;
const std::set<std::string> kTerminalTaskStates{"done", "failed", "blocked", "cancelled"};
const std::set<std::string> kTerminalGoalStates{"done", "failed", "cancelled"};

V I(std::int64_t value) { return value; }

std::string RandomHex(std::size_t bytes) {
  static thread_local std::mt19937_64 engine{std::random_device{}()};
  static constexpr std::array<char, 16> kHex{'0', '1', '2', '3', '4', '5', '6', '7',
                                             '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  std::string result;
  for (std::size_t i = 0; i < bytes; ++i) {
    const auto value = static_cast<unsigned>(engine() & 0xFFU);
    result.push_back(kHex[value >> 4U]);
    result.push_back(kHex[value & 0x0FU]);
  }
  return result;
}

}  // namespace

OfficeStore::OfficeStore(const std::filesystem::path& db_path) : db_(db_path) {
  InitializeSchema();
}

std::int64_t OfficeStore::NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

void OfficeStore::InitializeSchema() {
  db_.ExecScript(R"SQL(
CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS roles(
  name TEXT PRIMARY KEY, prompt TEXT NOT NULL, tools_json TEXT NOT NULL,
  source TEXT NOT NULL, approved INTEGER NOT NULL, created_at INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS agents(
  id TEXT PRIMARY KEY, role TEXT NOT NULL, state TEXT NOT NULL, task_id TEXT,
  room TEXT NOT NULL, heartbeat_at INTEGER NOT NULL, tokens INTEGER NOT NULL DEFAULT 0,
  turns INTEGER NOT NULL DEFAULT 0, created_at INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS goals(
  id TEXT PRIMARY KEY, text TEXT NOT NULL, origin TEXT NOT NULL, state TEXT NOT NULL,
  result TEXT, question TEXT, question_task TEXT, tokens INTEGER NOT NULL DEFAULT 0,
  rounds INTEGER NOT NULL DEFAULT 0, failures INTEGER NOT NULL DEFAULT 0,
  created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS goals_created ON goals(created_at);
CREATE TABLE IF NOT EXISTS tasks(
  id TEXT PRIMARY KEY, goal_id TEXT NOT NULL, key TEXT NOT NULL, title TEXT NOT NULL,
  goal TEXT NOT NULL, acceptance TEXT NOT NULL, role TEXT NOT NULL,
  depends_on_json TEXT NOT NULL, state TEXT NOT NULL, owner TEXT, lease_id TEXT,
  lease_until INTEGER, turns INTEGER NOT NULL DEFAULT 0, result TEXT,
  history_json TEXT NOT NULL DEFAULT '[]', changed_seq INTEGER NOT NULL DEFAULT 0,
  created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL);
-- The goal list counts the done tasks of each goal. With an index on goal_id
-- only, SQLite read all done tasks of the office for each goal.
DROP INDEX IF EXISTS tasks_goal;
CREATE INDEX IF NOT EXISTS tasks_goal_state ON tasks(goal_id, state);
DROP INDEX IF EXISTS tasks_state;
CREATE INDEX IF NOT EXISTS tasks_state_updated ON tasks(state, updated_at);
CREATE TABLE IF NOT EXISTS messages(
  id INTEGER PRIMARY KEY AUTOINCREMENT, goal_id TEXT NOT NULL, task_id TEXT NOT NULL,
  sender TEXT NOT NULL, recipient TEXT NOT NULL, kind TEXT NOT NULL, text TEXT NOT NULL,
  event_seq INTEGER NOT NULL, read_at INTEGER, handled INTEGER NOT NULL DEFAULT 0,
  created_at INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS messages_recipient ON messages(recipient, read_at);
CREATE INDEX IF NOT EXISTS messages_goal ON messages(goal_id, event_seq);
CREATE TABLE IF NOT EXISTS actions(
  id TEXT PRIMARY KEY, goal_id TEXT NOT NULL, task_id TEXT NOT NULL, agent_id TEXT NOT NULL,
  tool TEXT NOT NULL, effect TEXT NOT NULL, arguments_json TEXT NOT NULL, state TEXT NOT NULL,
  reason TEXT NOT NULL DEFAULT '', policy TEXT NOT NULL DEFAULT '', result_json TEXT,
  failures INTEGER NOT NULL DEFAULT 0, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS actions_state ON actions(state);
CREATE INDEX IF NOT EXISTS actions_task ON actions(task_id);
CREATE TABLE IF NOT EXISTS approvals(
  id TEXT PRIMARY KEY, kind TEXT NOT NULL, ref_id TEXT NOT NULL, goal_id TEXT NOT NULL,
  summary TEXT NOT NULL, check_reason TEXT NOT NULL, state TEXT NOT NULL,
  created_at INTEGER NOT NULL, decided_at INTEGER);
CREATE TABLE IF NOT EXISTS profiles(
  slot INTEGER PRIMARY KEY, role TEXT NOT NULL, text TEXT NOT NULL, state TEXT NOT NULL,
  profile_json TEXT, error TEXT NOT NULL DEFAULT '', attempts INTEGER NOT NULL DEFAULT 0,
  next_at INTEGER NOT NULL DEFAULT 0, updated_at INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS events(
  seq INTEGER PRIMARY KEY AUTOINCREMENT, kind TEXT NOT NULL, payload_json TEXT NOT NULL,
  created_at INTEGER NOT NULL);
)SQL");
  // Columns that came after the first office release. A task of kind `app`
  // belongs to an application, not to a goal.
  AddColumnIfMissing("roles", "priority",
                     "INTEGER NOT NULL DEFAULT " +
                         std::to_string(OfficeConfig::kLowestRolePriority));
  AddColumnIfMissing("roles", "agents", "INTEGER NOT NULL DEFAULT 0");
  AddColumnIfMissing("tasks", "kind", "TEXT NOT NULL DEFAULT 'goal'");
  AddColumnIfMissing("tasks", "origin", "TEXT NOT NULL DEFAULT ''");
  AddColumnIfMissing("tasks", "seen_at", "INTEGER");
  AddColumnIfMissing("goals", "result_schema_json", "TEXT");
  // `home_role`: universal for a universal agent, the role for an agent of a
  // role with fixed agents, empty for an agent on demand. `slot`: the index of
  // the `office.agents` entry of the agent.
  AddColumnIfMissing("agents", "home_role", "TEXT NOT NULL DEFAULT ''");
  AddColumnIfMissing("agents", "slot", "INTEGER");
  // The card of a goal for the operator: `card_state` is empty for a goal of
  // an older office (no card), else pending, ready or failed.
  AddColumnIfMissing("goals", "card_state", "TEXT NOT NULL DEFAULT ''");
  AddColumnIfMissing("goals", "card_title", "TEXT NOT NULL DEFAULT ''");
  AddColumnIfMissing("goals", "card_summary", "TEXT NOT NULL DEFAULT ''");
  AddColumnIfMissing("goals", "card_attempts", "INTEGER NOT NULL DEFAULT 0");
  AddColumnIfMissing("goals", "card_next_at", "INTEGER NOT NULL DEFAULT 0");
  db_.ExecScript("CREATE INDEX IF NOT EXISTS goals_card ON goals(card_state, created_at)");
  // The client of a goal (owner, origin_ref), the reason of a cancel (user,
  // age_limit, expired), the time of the open question and the principal
  // that decided an approval.
  AddColumnIfMissing("goals", "owner", "TEXT NOT NULL DEFAULT ''");
  AddColumnIfMissing("goals", "origin_ref", "TEXT NOT NULL DEFAULT ''");
  AddColumnIfMissing("goals", "cancel_reason", "TEXT NOT NULL DEFAULT ''");
  AddColumnIfMissing("goals", "question_at", "INTEGER NOT NULL DEFAULT 0");
  AddColumnIfMissing("approvals", "decided_by", "TEXT NOT NULL DEFAULT ''");
  db_.Exec("UPDATE goals SET question_at = updated_at WHERE state = 'needs_input' AND "
           "question_at = 0");
  // The roster at runtime. `source`: config for an `office.agents` entry,
  // runtime for a profile that the office API added or changed. `removed`:
  // the office API removed the agent of the entry. `overrides_json`: an
  // object of the client, kept as it is.
  AddColumnIfMissing("profiles", "source", "TEXT NOT NULL DEFAULT 'config'");
  AddColumnIfMissing("profiles", "removed", "INTEGER NOT NULL DEFAULT 0");
  AddColumnIfMissing("profiles", "overrides_json", "TEXT");
  // `config_text`: the configured text of an `office.agents` entry, also when
  // the office API changed the text of its profile.
  AddColumnIfMissing("profiles", "config_text", "TEXT");
  // `executor`: app for an action that an application runs, office for a
  // built-in reflection tool. `executor_state_json` and `next_run_at` keep a
  // running office action, for example the job of a skill fix.
  AddColumnIfMissing("actions", "executor", "TEXT NOT NULL DEFAULT 'app'");
  AddColumnIfMissing("actions", "executor_state_json", "TEXT");
  AddColumnIfMissing("actions", "next_run_at", "INTEGER NOT NULL DEFAULT 0");
  AddColumnIfMissing("tasks", "part_turns", "INTEGER NOT NULL DEFAULT 0");
  db_.ExecScript(
      "CREATE INDEX IF NOT EXISTS actions_executor ON actions(executor, state, next_run_at);\n"
      "CREATE INDEX IF NOT EXISTS goals_origin ON goals(origin, created_at);");
  // `role_agents`: the runtime number of agents of a role with fixed agents.
  // It applies while the configured number is `config_agents`.
  db_.ExecScript(R"SQL(
CREATE TABLE IF NOT EXISTS role_agents(
  role TEXT PRIMARY KEY, config_agents INTEGER NOT NULL, agents INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS limit_overrides(
  name TEXT PRIMARY KEY, value INTEGER NOT NULL, updated_at INTEGER NOT NULL);
)SQL");
}

void OfficeStore::AddColumnIfMissing(const std::string& table, const std::string& column,
                                     const std::string& definition) {
  for (const auto& row : db_.Query("PRAGMA table_info(" + table + ")")) {
    if (row.at("name") == column) {
      return;
    }
  }
  db_.ExecScript("ALTER TABLE " + table + " ADD COLUMN " + column + " " + definition);
}

template <typename Body>
auto OfficeStore::Transaction(Body&& body) {
  std::lock_guard lock(mutex_);
  db_.ExecScript("BEGIN IMMEDIATE");
  try {
    if constexpr (std::is_void_v<decltype(body())>) {
      body();
      db_.ExecScript("COMMIT");
      events_changed_.notify_all();
    } else {
      auto result = body();
      db_.ExecScript("COMMIT");
      events_changed_.notify_all();
      return result;
    }
  } catch (...) {
    db_.ExecScript("ROLLBACK");
    throw;
  }
}

json OfficeStore::Decode(json row) {
  json result = json::object();
  for (auto& [key, value] : row.items()) {
    constexpr std::string_view kSuffix = "_json";
    if (key.size() > kSuffix.size() && key.ends_with(kSuffix)) {
      const auto name = key.substr(0, key.size() - kSuffix.size());
      result[name] = value.is_string() ? json::parse(value.get<std::string>(), nullptr, false)
                                       : json(nullptr);
      continue;
    }
    result[key] = value;
  }
  return result;
}

std::int64_t OfficeStore::AppendEventLocked(const std::string& kind, const json& payload) {
  db_.Exec("INSERT INTO events(kind, payload_json, created_at) VALUES(?, ?, ?)",
           {kind, payload.dump(), I(NowMs())});
  const auto seq = db_.LastInsertId();
  if (seq % 1000 == 0) {
    db_.Exec("DELETE FROM events WHERE seq < ?", {I(seq - kEventsKept)});
  }
  return seq;
}

std::string OfficeStore::NextIdLocked(const std::string& prefix) {
  const std::string key = "next_" + prefix;
  const auto row = db_.QueryOne("SELECT value FROM meta WHERE key = ?", {key});
  const std::int64_t next = row ? std::stoll(row->at("value").get<std::string>()) : 1;
  db_.Exec("INSERT INTO meta(key, value) VALUES(?, ?) "
           "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
           {key, std::to_string(next + 1)});
  return prefix + "-" + std::to_string(next);
}

json OfficeStore::CreateAgentLocked(const std::string& role, const std::string& home_role,
                                    std::optional<int> slot) {
  const auto id = NextIdLocked("agent");
  const auto now = NowMs();
  db_.Exec("INSERT INTO agents(id, role, state, room, heartbeat_at, created_at, home_role, slot) "
           "VALUES(?, ?, 'idle', ?, ?, ?, ?, ?)",
           {id, role, "agent:" + id, I(now), I(now), home_role, slot ? I(*slot) : V(nullptr)});
  AppendEventLocked("agent", {{"id", id},
                              {"role", role},
                              {"state", "idle"},
                              {"room", "agent:" + id},
                              {"created", true}});
  return *AgentLocked(id);
}

void OfficeStore::SetRoleAgentsLocked(const std::string& role, int agents) {
  const auto override_row =
      db_.QueryOne("SELECT config_agents FROM role_agents WHERE role = ?", {role});
  const auto current = db_.QueryOne("SELECT agents FROM roles WHERE name = ?", {role});
  // Without an override the role has its configured number now.
  const auto config_agents = override_row ? override_row->at("config_agents").get<int>()
                                          : (current ? current->at("agents").get<int>() : 0);
  db_.Exec("INSERT INTO role_agents(role, config_agents, agents) VALUES(?, ?, ?) "
           "ON CONFLICT(role) DO UPDATE SET agents = excluded.agents",
           {role, I(config_agents), I(agents)});
  db_.Exec("UPDATE roles SET agents = ? WHERE name = ?", {I(agents), role});
}

int OfficeStore::NextRuntimeSlotLocked() {
  const auto row = db_.QueryOne("SELECT value FROM meta WHERE key = 'next_profile_slot'");
  const auto used =
      db_.QueryOne("SELECT COALESCE(MAX(slot), 0) AS slot FROM profiles")->at("slot").get<int>();
  // A damaged meta value counts as the first runtime slot. The largest used
  // slot keeps each slot unique, also after a lost or damaged meta row.
  int stored = kFirstRuntimeSlot;
  if (row && row->at("value").is_string()) {
    const auto& text = row->at("value").get_ref<const std::string&>();
    int parsed = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error == std::errc() && end == text.data() + text.size()) {
      stored = parsed;
    }
  }
  const int slot = std::max({stored, kFirstRuntimeSlot, used + 1});
  db_.Exec("INSERT INTO meta(key, value) VALUES('next_profile_slot', ?) "
           "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
           {std::to_string(slot + 1)});
  return slot;
}

void OfficeStore::SyncProfiles(const std::vector<OfficeConfig::AgentEntry>& entries) {
  Transaction([&] {
    // The profiles of runtime agents and the entries that the office API
    // changed are not entries of the configuration.
    db_.Exec("DELETE FROM profiles WHERE source = 'config' AND slot >= ?",
             {I(static_cast<std::int64_t>(entries.size()))});
    for (std::size_t index = 0; index < entries.size(); ++index) {
      const auto slot = static_cast<std::int64_t>(index);
      const auto& entry = entries[index];
      const auto old =
          db_.QueryOne("SELECT role, text, source FROM profiles WHERE slot = ?", {I(slot)});
      // A text change through the office API wins over the configured entry.
      const bool changed_by_api = old && old->at("source") != "config";
      const bool same = old && old->at("role") == entry.role && old->at("text") == entry.text;
      if (!changed_by_api && !same) {
        // A new or changed text: the model interprets it again, and a removed
        // agent of the entry comes back.
        db_.Exec("INSERT INTO profiles(slot, role, text, state, updated_at) "
                 "VALUES(?, ?, ?, 'pending', ?) ON CONFLICT(slot) DO UPDATE SET "
                 "role = excluded.role, text = excluded.text, state = 'pending', "
                 "profile_json = NULL, error = '', attempts = 0, next_at = 0, removed = 0, "
                 "updated_at = excluded.updated_at",
                 {I(slot), entry.role, entry.text, I(NowMs())});
        AppendEventLocked("profile", {{"slot", slot}, {"state", "pending"}});
      }
      // The configured text stays known for a profile with an API text: a
      // removed agent then waits for a change of this text.
      db_.Exec("UPDATE profiles SET config_text = ? WHERE slot = ?", {entry.text, I(slot)});
    }
  });
}

std::optional<json> OfficeStore::NextProfileJob() {
  std::lock_guard lock(mutex_);
  return db_.QueryOne(
      "SELECT slot, role, text, attempts FROM profiles WHERE state = 'pending' AND removed = 0 "
      "AND next_at <= ? ORDER BY slot LIMIT 1",
      {I(NowMs())});
}

void OfficeStore::SetProfile(int slot, const std::string& text, const json& profile) {
  Transaction([&] {
    const auto changed = db_.Exec(
        "UPDATE profiles SET state = 'ready', profile_json = ?, error = '', updated_at = ? "
        "WHERE slot = ? AND text = ?",
        {profile.dump(), I(NowMs()), I(slot), text});
    if (changed > 0) {
      AppendEventLocked("profile", {{"slot", slot},
                                    {"state", "ready"},
                                    {"name", profile.value("name", std::string())}});
    }
  });
}

void OfficeStore::FailProfile(int slot, const std::string& text, const std::string& error,
                              int max_attempts, std::int64_t retry_ms) {
  Transaction([&] {
    const auto row =
        db_.QueryOne("SELECT attempts FROM profiles WHERE slot = ? AND text = ?", {I(slot), text});
    if (!row) {
      return;
    }
    const auto attempts = row->at("attempts").get<int>() + 1;
    const std::string state = attempts >= max_attempts ? "failed" : "pending";
    db_.Exec("UPDATE profiles SET state = ?, error = ?, attempts = ?, next_at = ?, updated_at = ? "
             "WHERE slot = ?",
             {state, Clip(error, 400), I(attempts), I(NowMs() + retry_ms * attempts), I(NowMs()),
              I(slot)});
    AppendEventLocked("profile", {{"slot", slot}, {"state", state}});
  });
}

std::optional<json> OfficeStore::NextCardJob(std::int64_t max_age_ms) {
  std::lock_guard lock(mutex_);
  const auto now = NowMs();
  const auto expired =
      db_.Exec("UPDATE goals SET card_state = 'failed' WHERE card_state = 'pending' AND "
               "created_at < ?",
               {I(now - max_age_ms)});
  if (expired > 0) {
    AppendEventLocked("card", {{"state", "expired"}, {"count", expired}});
  }
  // The newest goal first: after a pause the new goals of the list get their
  // cards before the old ones.
  const auto goal = db_.QueryOne(
      "SELECT id, text FROM goals WHERE card_state = 'pending' AND card_next_at <= ? "
      "ORDER BY created_at DESC, rowid DESC LIMIT 1",
      {I(now)});
  if (!goal) {
    return std::nullopt;
  }
  json job{{"id", goal->at("id")}, {"text", goal->at("text")}, {"tasks", json::array()}};
  for (const auto& task :
       db_.Query("SELECT title, goal FROM tasks WHERE goal_id = ? ORDER BY created_at, id LIMIT 3",
                 {goal->at("id").get<std::string>()})) {
    job["tasks"].push_back({{"title", task.at("title")}, {"goal", task.at("goal")}});
  }
  return job;
}

void OfficeStore::SetCard(const std::string& goal_id, const json& card) {
  Transaction([&] {
    const auto changed = db_.Exec(
        "UPDATE goals SET card_state = 'ready', card_title = ?, card_summary = ? WHERE id = ?",
        {card.value("title", std::string()), card.value("summary", std::string()), goal_id});
    if (changed > 0) {
      AppendEventLocked("card", {{"id", goal_id}, {"state", "ready"}});
    }
  });
}

void OfficeStore::FailCard(const std::string& goal_id, const std::string& error,
                           int max_attempts, std::int64_t retry_ms) {
  Transaction([&] {
    const auto row = db_.QueryOne("SELECT card_attempts FROM goals WHERE id = ?", {goal_id});
    if (!row) {
      return;
    }
    const auto attempts = row->at("card_attempts").get<int>() + 1;
    const std::string state = attempts >= max_attempts ? "failed" : "pending";
    db_.Exec("UPDATE goals SET card_state = ?, card_attempts = ?, card_next_at = ? WHERE id = ?",
             {state, I(attempts), I(NowMs() + retry_ms * attempts), goal_id});
    AppendEventLocked("card", {{"id", goal_id}, {"state", state}, {"error", Clip(error, 200)}});
  });
}

void OfficeStore::SyncRoles(const std::vector<OfficeConfig::Role>& catalog) {
  Transaction([&] {
    // A configured role that the operator removed is not in the catalog.
    db_.Exec("DELETE FROM roles WHERE source = 'config'");
    for (const auto& role : catalog) {
      db_.Exec("INSERT INTO roles(name, prompt, tools_json, source, approved, priority, "
               "agents, created_at) VALUES(?, ?, ?, 'config', 1, ?, ?, ?) ON CONFLICT(name) DO "
               "UPDATE SET prompt = excluded.prompt, tools_json = excluded.tools_json, "
               "source = 'config', approved = 1, priority = excluded.priority, "
               "agents = excluded.agents",
               {role.name, role.prompt, json(role.tools).dump(), I(role.priority),
                I(role.agents), I(NowMs())});
    }
    // A runtime number of agents applies while the configured number stays;
    // a new configured number or a removed role drops it.
    for (const auto& row : db_.Query(
             "SELECT o.role, o.config_agents, o.agents, r.agents AS configured FROM role_agents o "
             "LEFT JOIN roles r ON r.name = o.role")) {
      const auto role = row.at("role").get<std::string>();
      if (!row.at("configured").is_null() && row.at("configured") == row.at("config_agents")) {
        db_.Exec("UPDATE roles SET agents = ? WHERE name = ?",
                 {I(row.at("agents").get<std::int64_t>()), role});
      } else {
        db_.Exec("DELETE FROM role_agents WHERE role = ?", {role});
      }
    }
  });
}

void OfficeStore::ReconcileAgents() {
  Transaction([&] { ReconcileAgentsLocked(); });
}

bool OfficeStore::UsesUniversalAgentsLocked() {
  // A removed entry still counts: an office whose universal agents the
  // office API removed does not go back to agents on demand.
  return db_.QueryOne("SELECT COUNT(*) AS n FROM profiles WHERE role = ''")->at("n").get<int>() >
         0;
}

void OfficeStore::ReconcileAgentsLocked() {
  const auto remove = [&](const json& agent) {
    const auto id = agent.at("id").get<std::string>();
    db_.Exec("DELETE FROM agents WHERE id = ?", {id});
    AppendEventLocked("agent", {{"id", id}, {"role", agent.at("role")}, {"removed", true}});
  };
  const std::string universal = OfficeConfig::kUniversalRole;
  // A free universal agent goes back to the universal role.
  for (const auto& agent :
       db_.Query("SELECT id FROM agents WHERE home_role = ? AND role != ? AND "
                 "state IN ('idle', 'stopped')",
                 {universal, universal})) {
    const auto id = agent.at("id").get<std::string>();
    db_.Exec("UPDATE agents SET role = ? WHERE id = ?", {universal, id});
    AppendEventLocked("agent", {{"id", id}, {"role", universal}});
  }
  // Agents of a role with fixed agents keep that role. The agents of a role
  // that has no fixed agents now become agents on demand.
  db_.Exec("UPDATE agents SET home_role = '' WHERE home_role NOT IN ('', ?) AND home_role NOT IN "
           "(SELECT name FROM roles WHERE agents > 0)",
           {universal});
  db_.Exec("UPDATE agents SET home_role = role WHERE home_role = '' AND role IN "
           "(SELECT name FROM roles WHERE agents > 0)");
  for (const auto& agent :
       db_.Query("SELECT * FROM agents WHERE state IN ('idle', 'stopped') AND role NOT IN "
                 "(SELECT name FROM roles) AND home_role != ? ORDER BY created_at, id",
                 {universal})) {
    remove(agent);
  }
  // One universal agent for each `office.agents` entry without a role. With
  // universal agents, the office starts no agents on demand. A removed
  // entry has no agent.
  const bool uses_universal = UsesUniversalAgentsLocked();
  std::set<std::int64_t> universal_slots;
  for (const auto& row : db_.Query(
           "SELECT slot FROM profiles WHERE role = '' AND removed = 0 ORDER BY slot")) {
    universal_slots.insert(row.at("slot").get<std::int64_t>());
  }
  for (const auto& agent : db_.Query(
           "SELECT * FROM agents WHERE state IN ('idle', 'stopped') AND (home_role = '' OR "
           "(home_role = ? AND (slot IS NULL OR slot NOT IN (SELECT slot FROM profiles WHERE "
           "role = '' AND removed = 0))))",
           {universal})) {
    if (uses_universal || agent.at("home_role") == universal) {
      remove(agent);
    }
  }
  for (const auto slot : universal_slots) {
    if (!db_.QueryOne("SELECT id FROM agents WHERE home_role = ? AND slot = ?",
                      {universal, I(slot)})) {
      CreateAgentLocked(universal, universal, static_cast<int>(slot));
    }
  }
  for (const auto& role : db_.Query("SELECT name, agents FROM roles WHERE agents > 0")) {
    const auto name = role.at("name").get<std::string>();
    const auto wanted = role.at("agents").get<int>();
    auto count =
        db_.QueryOne("SELECT COUNT(*) AS n FROM agents WHERE role = ?", {name})->at("n").get<int>();
    for (; count < wanted; ++count) {
      CreateAgentLocked(name, name, std::nullopt);
    }
    if (count > wanted) {
      // The newest free agents go first. A working extra agent goes when it is free.
      for (const auto& agent :
           db_.Query("SELECT * FROM agents WHERE role = ? AND state IN ('idle', 'stopped') "
                     "ORDER BY created_at DESC, id DESC LIMIT ?",
                     {name, I(count - wanted)})) {
        remove(agent);
      }
    }
    // The `office.agents` entries of the role go to its agents in order:
    // the oldest agent gets the lowest slot. A runtime profile can so go to
    // an older agent without a profile and not to the agent that it started.
    const auto slots = db_.Query(
        "SELECT slot FROM profiles WHERE role = ? AND removed = 0 ORDER BY slot", {name});
    std::size_t next = 0;
    for (const auto& agent : db_.Query(
             "SELECT id, slot FROM agents WHERE role = ? ORDER BY created_at, id", {name})) {
      const auto slot = next < slots.size() ? json(slots[next++].at("slot")) : json(nullptr);
      if (agent.at("slot") != slot) {
        db_.Exec("UPDATE agents SET slot = ? WHERE id = ?",
                 {slot.is_null() ? V(nullptr) : I(slot.get<std::int64_t>()),
                  agent.at("id").get<std::string>()});
      }
    }
  }
}

void OfficeStore::RecoverAfterRestart() {
  Transaction([&] {
    // The application of a leased application task runs its model call
    // outside the office, so that lease and its agent stay.
    for (const auto& task :
         db_.Query("SELECT * FROM tasks WHERE state = 'leased' AND kind = 'goal'")) {
      SetTaskStateLocked(task, "ready");
    }
    for (const auto& agent : db_.Query(
             "SELECT * FROM agents WHERE state = 'working' AND (task_id IS NULL OR task_id NOT IN "
             "(SELECT id FROM tasks WHERE kind = 'app' AND state = 'leased'))")) {
      const auto id = agent.at("id").get<std::string>();
      SetAgentLocked(id, "idle", std::nullopt, "agent:" + id);
    }
    db_.Exec("UPDATE goals SET state = CASE WHEN EXISTS (SELECT 1 FROM approvals p WHERE "
             "p.goal_id = goals.id AND p.state = 'pending') THEN 'waiting_approval' ELSE "
             "'running' END, updated_at = ? WHERE state = 'merging'",
             {I(NowMs())});
    db_.Exec("INSERT INTO meta(key, value) VALUES('orchestrator', ?) "
             "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
             {json{{"state", "idle"}, {"room", "orchestrator"}, {"goal_id", ""}}.dump()});
    AppendEventLocked("office", {{"state", "started"}});
  });
}

json OfficeStore::Roles() {
  std::lock_guard lock(mutex_);
  json result = json::array();
  for (auto& row : db_.Query("SELECT * FROM roles ORDER BY priority, created_at, name")) {
    result.push_back(Decode(std::move(row)));
  }
  return result;
}

std::optional<json> OfficeStore::Role(const std::string& name) {
  std::lock_guard lock(mutex_);
  auto row = db_.QueryOne("SELECT * FROM roles WHERE name = ?", {name});
  if (!row) {
    return std::nullopt;
  }
  return Decode(std::move(*row));
}

void OfficeStore::ProposeRole(const std::string& goal_id, const std::string& name,
                              const std::string& prompt, const std::vector<std::string>& tools) {
  Transaction([&] {
    if (db_.QueryOne("SELECT name FROM roles WHERE name = ?", {name})) {
      return;
    }
    db_.Exec("INSERT INTO roles(name, prompt, tools_json, source, approved, created_at) "
             "VALUES(?, ?, ?, 'orchestrator', 0, ?)",
             {name, prompt, json(tools).dump(), I(NowMs())});
    const auto id = NextIdLocked("approval");
    const std::string summary = "New role '" + name + "': " + Clip(prompt, 400) +
                                (tools.empty() ? "" : " Tools: " + json(tools).dump());
    db_.Exec("INSERT INTO approvals(id, kind, ref_id, goal_id, summary, check_reason, state, "
             "created_at) VALUES(?, 'role', ?, ?, ?, '', 'pending', ?)",
             {id, name, goal_id, summary, I(NowMs())});
    AppendEventLocked("approval", {{"id", id},
                                   {"kind", "role"},
                                   {"ref_id", name},
                                   {"goal_id", goal_id},
                                   {"state", "pending"},
                                   {"summary", summary}});
    MarkGoalWaitingLocked(goal_id);
  });
}

json OfficeStore::CreateGoal(const std::string& text, const std::string& origin,
                             const json& result_schema, const json& tasks,
                             const std::string& owner, const std::string& origin_ref) {
  const auto id = Transaction([&] {
    const auto goal_id = NextIdLocked("goal");
    const auto now = NowMs();
    const std::string state = tasks.empty() ? "planning" : "running";
    db_.Exec("INSERT INTO goals(id, text, origin, state, result_schema_json, created_at, "
             "updated_at, card_state, owner, origin_ref) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, 'pending', ?, ?)",
             {goal_id, text, origin, state,
              result_schema.is_null() ? V(nullptr) : V(result_schema.dump()), I(now), I(now),
              owner, origin_ref});
    json event{{"id", goal_id}, {"state", state}, {"text", Clip(text, 400)}, {"origin", origin}};
    if (!owner.empty()) {
      event["owner"] = owner;
    }
    if (!origin_ref.empty()) {
      event["origin_ref"] = origin_ref;
    }
    AppendEventLocked("goal", event);
    AddTasksLocked(goal_id, tasks);
    return goal_id;
  });
  if (!tasks.empty()) {
    RefreshTasks();
  }
  std::lock_guard lock(mutex_);
  return GoalLocked(id);
}

json OfficeStore::GoalLocked(const std::string& id) {
  auto row = db_.QueryOne("SELECT * FROM goals WHERE id = ?", {id});
  if (!row) {
    return nullptr;
  }
  json goal = Decode(std::move(*row));
  goal["tasks"] = json::array();
  for (auto& task :
       db_.Query("SELECT * FROM tasks WHERE goal_id = ? ORDER BY created_at, id", {id})) {
    goal["tasks"].push_back(Decode(std::move(task)));
  }
  return goal;
}

std::optional<json> OfficeStore::Goal(const std::string& id) {
  std::lock_guard lock(mutex_);
  auto goal = GoalLocked(id);
  if (goal.is_null()) {
    return std::nullopt;
  }
  return goal;
}

json OfficeStore::Goals(int limit) {
  std::lock_guard lock(mutex_);
  json result = json::array();
  for (auto& row : db_.Query(
           "SELECT g.*, (SELECT COUNT(*) FROM tasks t WHERE t.goal_id = g.id) AS task_count, "
           "(SELECT COUNT(*) FROM tasks t WHERE t.goal_id = g.id AND t.state = 'done') "
           "AS done_count FROM goals g ORDER BY g.created_at DESC LIMIT ?",
           {I(limit)})) {
    result.push_back(Decode(std::move(row)));
  }
  return result;
}

void OfficeStore::SetGoalState(const std::string& id, const std::string& requested,
                               const std::optional<std::string>& result) {
  Transaction([&] {
    const auto state = requested == "running" ? ResumedGoalStateLocked(id) : requested;
    if (result) {
      db_.Exec("UPDATE goals SET state = ?, result = ?, updated_at = ? WHERE id = ?",
               {state, *result, I(NowMs()), id});
    } else {
      db_.Exec("UPDATE goals SET state = ?, updated_at = ? WHERE id = ?",
               {state, I(NowMs()), id});
    }
    json payload{{"id", id}, {"state", state}};
    if (result) {
      payload["result"] = Clip(*result, 2000);
    }
    AppendEventLocked("goal", payload);
  });
}

void OfficeStore::FailGoalLocked(const std::string& id, const std::string& reason) {
  db_.Exec("UPDATE goals SET state = 'failed', result = ?, updated_at = ? WHERE id = ?",
           {reason, I(NowMs()), id});
  for (const auto& task : db_.Query("SELECT * FROM tasks WHERE goal_id = ?", {id})) {
    if (!kTerminalTaskStates.contains(task.at("state").get<std::string>())) {
      SetTaskStateLocked(task, "cancelled", reason);
    }
  }
  AppendEventLocked("goal", {{"id", id}, {"state", "failed"}, {"result", reason}});
}

void OfficeStore::CountGoalFailure(const std::string& id, int max_failures) {
  Transaction([&] {
    db_.Exec("UPDATE goals SET failures = failures + 1, updated_at = ? WHERE id = ?",
             {I(NowMs()), id});
    const auto row = db_.QueryOne("SELECT failures, state FROM goals WHERE id = ?", {id});
    if (row && row->at("failures").get<int>() >= max_failures &&
        !kTerminalGoalStates.contains(row->at("state").get<std::string>())) {
      FailGoalLocked(id, "The orchestrator could not process the goal.");
    }
  });
}

void OfficeStore::NextGoalRound(const std::string& id) {
  Transaction([&] {
    const auto state = ResumedGoalStateLocked(id);
    db_.Exec("UPDATE goals SET rounds = rounds + 1, state = ?, updated_at = ? WHERE id = ?",
             {state, I(NowMs()), id});
    AppendEventLocked("goal", {{"id", id}, {"state", state}});
  });
}

void OfficeStore::AskUser(const std::string& goal_id, const std::string& task_id,
                          const std::string& question) {
  Transaction([&] {
    db_.Exec("UPDATE goals SET state = 'needs_input', question = ?, question_task = ?, "
             "question_at = ?, updated_at = ? WHERE id = ?",
             {question, task_id, I(NowMs()), I(NowMs()), goal_id});
    // 2: the orchestrator gave the question to the user.
    db_.Exec("UPDATE messages SET handled = 2 WHERE task_id = ? AND recipient = 'orchestrator' "
             "AND kind = 'question' AND handled = 0",
             {task_id});
    AppendEventLocked("goal", {{"id", goal_id},
                               {"state", "needs_input"},
                               {"question", question},
                               {"task_id", task_id}});
  });
}

void OfficeStore::ResolveQuestionLocked(const json& goal, const std::string& text,
                                        const std::string& marker) {
  const auto goal_id = goal.at("id").get<std::string>();
  const auto task_id = goal.at("question_task").is_string()
                           ? goal.at("question_task").get<std::string>()
                           : std::string();
  const auto task = TaskLocked(task_id);
  const auto state = ResumedGoalStateLocked(goal_id);
  db_.Exec("UPDATE goals SET state = ?, question = NULL, question_task = NULL, "
           "question_at = 0, updated_at = ? WHERE id = ?",
           {state, I(NowMs()), goal_id});
  AppendEventLocked("goal", {{"id", goal_id}, {"state", state}, {marker, true}});
  if (task && task->at("owner").is_string()) {
    const auto owner = task->at("owner").get<std::string>();
    const auto seq = AppendEventLocked("message", {{"goal_id", goal_id},
                                                   {"task_id", task_id},
                                                   {"from", "orchestrator"},
                                                   {"to", owner},
                                                   {"kind", "answer"},
                                                   {"text", text}});
    db_.Exec("INSERT INTO messages(goal_id, task_id, sender, recipient, kind, text, event_seq, "
             "created_at) VALUES(?, ?, 'orchestrator', ?, 'answer', ?, ?, ?)",
             {goal_id, task_id, owner, text, I(seq), I(NowMs())});
  }
  db_.Exec("UPDATE messages SET handled = 1 WHERE task_id = ? AND recipient = 'orchestrator' "
           "AND kind = 'question' AND handled = 2",
           {task_id});
}

bool OfficeStore::AnswerGoal(const std::string& goal_id, const std::string& text) {
  const auto answered = Transaction([&] {
    const auto goal = db_.QueryOne("SELECT * FROM goals WHERE id = ?", {goal_id});
    if (!goal || goal->at("state") != "needs_input") {
      return false;
    }
    ResolveQuestionLocked(*goal, "Answer of the user: " + text, "answered");
    return true;
  });
  if (answered) {
    RefreshTasks();
  }
  return answered;
}

int OfficeStore::ExpireQuestions(std::int64_t max_age_ms) {
  const int count = Transaction([&] {
    int expired = 0;
    for (const auto& goal :
         db_.Query("SELECT * FROM goals WHERE state = 'needs_input' AND question_at > 0 AND "
                   "question_at < ?",
                   {I(NowMs() - max_age_ms)})) {
      ResolveQuestionLocked(goal,
                            "No answer of the user: the question expired. Go on without the "
                            "answer if you can; else end the task and say what is missing.",
                            "expired");
      ++expired;
    }
    return expired;
  });
  if (count > 0) {
    RefreshTasks();
  }
  return count;
}

bool OfficeStore::CancelGoal(const std::string& id, const std::string& reason) {
  return Transaction([&] { return CancelGoalLocked(id, reason); });
}

int OfficeStore::CancelOldGoals(std::int64_t max_age_ms) {
  return Transaction([&] {
    int count = 0;
    for (const auto& goal :
         db_.Query("SELECT id FROM goals WHERE created_at < ? AND state NOT IN "
                   "('done', 'failed', 'cancelled') AND origin NOT LIKE ?",
                   {I(NowMs() - max_age_ms),
                    std::string(OfficeReflectionCatalog::kGoalOriginPrefix) + "%"})) {
      if (CancelGoalLocked(goal.at("id").get<std::string>(), "age_limit")) {
        ++count;
      }
    }
    return count;
  });
}

int OfficeStore::PruneEndedGoals(std::int64_t keep_ms, int limit) {
  return Transaction([&] {
    const auto cutoff = NowMs() - keep_ms;
    // created_at <= updated_at: the goals_created index limits the scan.
    const auto goals = db_.Query(
        "SELECT g.id FROM goals g WHERE g.created_at < ? AND g.updated_at < ? AND "
        "g.state IN ('done', 'failed', 'cancelled') AND EXISTS ("
        "SELECT 1 FROM goals n WHERE n.origin = g.origin AND n.created_at > g.created_at) "
        "ORDER BY g.created_at LIMIT ?",
        {I(cutoff), I(cutoff), I(limit)});
    for (const auto& goal : goals) {
      const auto id = goal.at("id").get<std::string>();
      db_.Exec("DELETE FROM actions WHERE task_id IN (SELECT id FROM tasks WHERE goal_id = ?)",
               {id});
      db_.Exec("DELETE FROM messages WHERE goal_id = ?", {id});
      db_.Exec("DELETE FROM approvals WHERE goal_id = ?", {id});
      db_.Exec("DELETE FROM tasks WHERE goal_id = ?", {id});
      db_.Exec("DELETE FROM goals WHERE id = ?", {id});
    }
    return static_cast<int>(goals.size());
  });
}

std::optional<json> OfficeStore::LastGoalOfOrigin(const std::string& origin) {
  std::lock_guard lock(mutex_);
  return db_.QueryOne(
      "SELECT id, state, created_at FROM goals WHERE origin = ? ORDER BY created_at DESC "
      "LIMIT 1",
      {origin});
}

bool OfficeStore::CancelGoalLocked(const std::string& id, const std::string& reason) {
  const auto goal = db_.QueryOne("SELECT state FROM goals WHERE id = ?", {id});
  if (!goal || kTerminalGoalStates.contains(goal->at("state").get<std::string>())) {
    return false;
  }
  db_.Exec("UPDATE goals SET state = 'cancelled', cancel_reason = ?, updated_at = ? WHERE id = ?",
           {reason, I(NowMs()), id});
  for (const auto& task : db_.Query("SELECT * FROM tasks WHERE goal_id = ?", {id})) {
    if (!kTerminalTaskStates.contains(task.at("state").get<std::string>())) {
      SetTaskStateLocked(task, "cancelled", "The goal was cancelled.");
      if (task.at("owner").is_string()) {
        const auto owner = task.at("owner").get<std::string>();
        const auto agent = AgentLocked(owner);
        if (agent && agent->at("task_id") == task.at("id")) {
          SetAgentLocked(owner, "idle", std::nullopt, "agent:" + owner);
        }
      }
    }
  }
  db_.Exec("UPDATE actions SET state = 'cancelled', updated_at = ? WHERE goal_id = ? AND "
           "state IN ('approved', 'checking', 'awaiting_user')",
           {I(NowMs()), id});
  db_.Exec("UPDATE approvals SET state = 'cancelled', decided_at = ? WHERE goal_id = ? AND "
           "state = 'pending'",
           {I(NowMs()), id});
  AppendEventLocked("goal", {{"id", id}, {"state", "cancelled"}, {"cancel_reason", reason}});
  return true;
}

std::string OfficeStore::ResumedGoalStateLocked(const std::string& goal_id) {
  return db_.QueryOne("SELECT id FROM approvals WHERE goal_id = ? AND state = 'pending' LIMIT 1",
                      {goal_id})
             ? "waiting_approval"
             : "running";
}

void OfficeStore::MarkGoalWaitingLocked(const std::string& goal_id) {
  const auto goal = db_.QueryOne("SELECT state FROM goals WHERE id = ?", {goal_id});
  if (!goal || goal->at("state") != "running") {
    return;
  }
  db_.Exec("UPDATE goals SET state = 'waiting_approval', updated_at = ? WHERE id = ?",
           {I(NowMs()), goal_id});
  AppendEventLocked("goal", {{"id", goal_id}, {"state", "waiting_approval"}});
}

void OfficeStore::ResumeGoalAfterApprovalLocked(const std::string& goal_id) {
  const auto goal = db_.QueryOne("SELECT state FROM goals WHERE id = ?", {goal_id});
  if (!goal || goal->at("state") != "waiting_approval" ||
      ResumedGoalStateLocked(goal_id) != "running") {
    return;
  }
  db_.Exec("UPDATE goals SET state = 'running', updated_at = ? WHERE id = ?",
           {I(NowMs()), goal_id});
  AppendEventLocked("goal", {{"id", goal_id}, {"state", "running"}});
}

bool OfficeStore::AddGoalTokens(const std::string& goal_id, std::int64_t tokens,
                                std::int64_t budget) {
  return Transaction([&] {
    db_.Exec("UPDATE goals SET tokens = tokens + ? WHERE id = ?", {I(tokens), goal_id});
    const auto row = db_.QueryOne("SELECT tokens, state FROM goals WHERE id = ?", {goal_id});
    if (!row) {
      return false;
    }
    if (row->at("tokens").get<std::int64_t>() <= budget) {
      return true;
    }
    if (!kTerminalGoalStates.contains(row->at("state").get<std::string>())) {
      FailGoalLocked(goal_id, "The goal used its token budget.");
    }
    return false;
  });
}

void OfficeStore::AddTasks(const std::string& goal_id, const json& tasks) {
  Transaction([&] { AddTasksLocked(goal_id, tasks); });
  RefreshTasks();
}

void OfficeStore::AddTasksLocked(const std::string& goal_id, const json& tasks) {
  std::map<std::string, std::string> ids;
  for (const auto& existing :
       db_.Query("SELECT id, key FROM tasks WHERE goal_id = ?", {goal_id})) {
    ids[existing.at("key").get<std::string>()] = existing.at("id").get<std::string>();
  }
  std::vector<std::pair<std::string, json>> created;
  for (const auto& task : tasks) {
    auto key = task.value("key", std::string());
    if (key.empty() || ids.contains(key)) {
      key = "t" + std::to_string(ids.size() + 1);
    }
    ids[key] = NextIdLocked("task");
    created.emplace_back(key, task);
  }
  for (const auto& [key, task] : created) {
    json depends = json::array();
    for (const auto& dependency : task.value("depends_on", json::array())) {
      if (dependency.is_string() && ids.contains(dependency.get<std::string>()) &&
          dependency.get<std::string>() != key) {
        depends.push_back(ids.at(dependency.get<std::string>()));
      }
    }
    const auto now = NowMs();
    const auto& id = ids.at(key);
    const auto title = Clip(task.value("title", key), 200);
    const auto role = task.value("role", std::string("writer"));
    db_.Exec("INSERT INTO tasks(id, goal_id, key, title, goal, acceptance, role, "
             "depends_on_json, state, created_at, updated_at) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, ?, 'waiting', ?, ?)",
             {id, goal_id, key, title, task.value("goal", std::string()),
              task.value("acceptance", std::string()), role, depends.dump(), I(now), I(now)});
    AppendEventLocked("task", {{"id", id},
                               {"goal_id", goal_id},
                               {"state", "waiting"},
                               {"title", title},
                               {"role", role},
                               {"depends_on", depends}});
  }
}

void OfficeStore::SetTaskStateLocked(const json& task, const std::string& state,
                                     const std::string& result) {
  const auto seq = AppendEventLocked("task", {{"id", task.at("id")},
                                              {"goal_id", task.at("goal_id")},
                                              {"state", state},
                                              {"owner", task.value("owner", json(nullptr))},
                                              {"role", task.value("role", std::string())},
                                              {"title", task.value("title", std::string())},
                                              {"result", Clip(result, 1000)}});
  const bool keep_lease = state == "leased";
  const auto id = task.at("id").get<std::string>();
  const std::string sql =
      std::string("UPDATE tasks SET state = ?, changed_seq = ?, updated_at = ?") +
      (result.empty() ? "" : ", result = ?") +
      (keep_lease ? "" : ", lease_id = NULL, lease_until = NULL") + " WHERE id = ?";
  if (result.empty()) {
    db_.Exec(sql, {state, I(seq), I(NowMs()), id});
  } else {
    db_.Exec(sql, {state, I(seq), I(NowMs()), result, id});
  }
}

void OfficeStore::SetAgentLocked(const std::string& id, const std::string& state,
                                 const std::optional<std::string>& task_id,
                                 const std::string& room) {
  db_.Exec("UPDATE agents SET state = ?, task_id = ?, room = ?, heartbeat_at = ? WHERE id = ?",
           {state, task_id ? V(*task_id) : V(nullptr), room, I(NowMs()), id});
  const auto agent = db_.QueryOne("SELECT role FROM agents WHERE id = ?", {id});
  AppendEventLocked("agent", {{"id", id},
                              {"state", state},
                              {"task_id", task_id ? json(*task_id) : json(nullptr)},
                              {"room", room},
                              {"role", agent ? agent->at("role") : json(nullptr)}});
}

void OfficeStore::RefreshTasks() {
  Transaction([&] {
    for (const auto& task : db_.Query("SELECT * FROM tasks WHERE state = 'waiting'")) {
      const auto role = db_.QueryOne("SELECT approved FROM roles WHERE name = ?",
                                     {task.at("role").get<std::string>()});
      if (!role || role->at("approved").get<int>() < 0) {
        SetTaskStateLocked(task, "cancelled", "The role of the task is not available.");
        continue;
      }
      bool ready = role->at("approved").get<int>() > 0;
      bool cancelled = false;
      for (const auto& dependency :
           json::parse(task.at("depends_on_json").get<std::string>())) {
        const auto row =
            db_.QueryOne("SELECT state FROM tasks WHERE id = ?", {dependency.get<std::string>()});
        const auto state = row ? row->at("state").get<std::string>() : std::string("cancelled");
        if (state != "done") {
          ready = false;
        }
        if (kTerminalTaskStates.contains(state) && state != "done") {
          cancelled = true;
        }
      }
      if (cancelled) {
        SetTaskStateLocked(task, "cancelled", "A task that this task needs did not finish.");
      } else if (ready) {
        SetTaskStateLocked(task, "ready");
      }
    }
    const auto resume = [&](const json& task) {
      SetTaskStateLocked(task, "ready");
      if (task.at("owner").is_string()) {
        const auto owner = task.at("owner").get<std::string>();
        const auto agent = AgentLocked(owner);
        if (agent && agent->at("state") == "waiting" && agent->at("task_id") == task.at("id")) {
          SetAgentLocked(owner, "idle", std::nullopt, "agent:" + owner);
        }
      }
    };
    for (const auto& task : db_.Query("SELECT * FROM tasks WHERE state = 'waiting_action'")) {
      const auto open = db_.QueryOne(
          "SELECT COUNT(*) AS n FROM actions WHERE task_id = ? AND "
          "state IN ('approved', 'checking', 'awaiting_user')",
          {task.at("id").get<std::string>()});
      if (open && open->at("n").get<int>() == 0) {
        resume(task);
      }
    }
    for (const auto& task : db_.Query("SELECT * FROM tasks WHERE state = 'waiting_answer'")) {
      const auto open = db_.QueryOne(
          "SELECT COUNT(*) AS n FROM messages WHERE task_id = ? AND recipient = 'orchestrator' "
          "AND kind = 'question' AND handled IN (0, 2)",
          {task.at("id").get<std::string>()});
      if (open && open->at("n").get<int>() == 0) {
        resume(task);
      }
    }
  });
}

std::optional<OfficeLease> OfficeStore::LeaseNextTask(int max_agents, int lease_seconds) {
  return Transaction([&]() -> std::optional<OfficeLease> {
    // Role priority first (0 is the most important), then the oldest task.
    const auto tasks = db_.Query(
        "SELECT t.* FROM tasks t LEFT JOIN roles r ON r.name = t.role WHERE t.state = 'ready' "
        "ORDER BY COALESCE(r.priority, ?), t.created_at, t.id LIMIT 64",
        {I(OfficeConfig::kLowestRolePriority)});
    for (const auto& task : tasks) {
      const auto role = task.at("role").get<std::string>();
      const auto task_id = task.at("id").get<std::string>();
      // A role with a fixed number of agents uses only its own agents: the
      // task waits until one of them is free.
      const auto fixed = db_.QueryOne("SELECT agents FROM roles WHERE name = ? AND agents > 0",
                                      {role});
      std::optional<json> agent;
      if (task.at("owner").is_string()) {
        // The former agent of the task, if it is free and can take the role.
        agent = db_.QueryOne(
            "SELECT * FROM agents WHERE id = ? AND state IN ('idle', 'stopped') AND (role = ? OR "
            "(? = 0 AND role NOT IN (SELECT name FROM roles WHERE agents > 0)))",
            {task.at("owner").get<std::string>(), role, I(fixed ? 1 : 0)});
      }
      // A free agent of the role: the agent that is free for the longest time
      // goes first, so the work goes round. A universal agent keeps the role
      // of its last task until the next reconcile; it is not an agent of that
      // role here, but one of the free universal agents below.
      if (!agent) {
        agent = db_.QueryOne(
            "SELECT * FROM agents WHERE role = ? AND home_role != ? AND "
            "state IN ('idle', 'stopped') ORDER BY heartbeat_at, created_at, id LIMIT 1",
            {role, std::string(OfficeConfig::kUniversalRole)});
      }
      if (fixed) {
        if (!agent) {
          continue;
        }
      } else if (!agent) {
        const auto count = db_.QueryOne("SELECT COUNT(*) AS n FROM agents");
        if (count && count->at("n").get<int>() < max_agents && !UsesUniversalAgentsLocked()) {
          agent = CreateAgentLocked(role, "", std::nullopt);
        }
      }
      if (!agent && !fixed) {
        // A free agent of another role takes the role of the task. The agents
        // of a role with a fixed number of agents keep their role.
        agent = db_.QueryOne(
            "SELECT * FROM agents WHERE state IN ('idle', 'stopped') AND role NOT IN "
            "(SELECT name FROM roles WHERE agents > 0) "
            "ORDER BY heartbeat_at, created_at, id LIMIT 1");
      }
      if (!agent) {
        // No agent for this task. A task of a role with its own agents can
        // still go.
        continue;
      }
      const auto agent_id = agent->at("id").get<std::string>();
      if (agent->at("role") != role) {
        db_.Exec("UPDATE agents SET role = ? WHERE id = ?", {role, agent_id});
      }
      const auto lease_id = RandomHex(8);
      db_.Exec("UPDATE tasks SET owner = ?, lease_id = ?, lease_until = ? WHERE id = ?",
               {agent_id, lease_id, I(NowMs() + lease_seconds * 1000LL), task_id});
      SetTaskStateLocked(*TaskLocked(task_id), "leased");
      // An application task is a model call of the application.
      SetAgentLocked(agent_id, "working", task_id,
                     task.at("kind") == "app" ? "infer" : "task-board");
      return OfficeLease{*TaskLocked(task_id), *AgentLocked(agent_id), lease_id};
    }
    return std::nullopt;
  });
}

bool OfficeStore::RenewLease(const std::string& task_id, const std::string& lease_id,
                             int lease_seconds) {
  std::lock_guard lock(mutex_);
  const auto changed = db_.Exec(
      "UPDATE tasks SET lease_until = ?, seen_at = ? WHERE id = ? AND lease_id = ? AND "
      "state = 'leased'",
      {I(NowMs() + lease_seconds * 1000LL), I(NowMs()), task_id, lease_id});
  if (changed > 0) {
    db_.Exec("UPDATE agents SET heartbeat_at = ? WHERE task_id = ?", {I(NowMs()), task_id});
  }
  return changed > 0;
}

bool OfficeStore::HoldsLease(const std::string& task_id, const std::string& lease_id) {
  std::lock_guard lock(mutex_);
  return db_
      .QueryOne("SELECT id FROM tasks WHERE id = ? AND lease_id = ? AND state = 'leased'",
                {task_id, lease_id})
      .has_value();
}

bool OfficeStore::RecordTurn(const std::string& task_id, const std::string& lease_id,
                             const json& entry, bool part_read) {
  return Transaction([&] {
    const auto task = db_.QueryOne(
        "SELECT history_json, part_turns FROM tasks WHERE id = ? AND lease_id = ? AND "
        "state = 'leased'",
        {task_id, lease_id});
    if (!task) {
      return false;
    }
    auto history = json::parse(task->at("history_json").get<std::string>());
    history.push_back(entry);
    // The prompt uses only the last turns; the shared log keeps all of them.
    while (history.size() > 12) {
      history.erase(history.begin());
    }
    const bool free_turn = part_read && task->at("part_turns").get<int>() < kMaxPartTurns;
    db_.Exec(free_turn ? "UPDATE tasks SET history_json = ?, part_turns = part_turns + 1, "
                         "updated_at = ? WHERE id = ?"
                       : "UPDATE tasks SET history_json = ?, turns = turns + 1, updated_at = ? "
                         "WHERE id = ?",
             {history.dump(), I(NowMs()), task_id});
    db_.Exec("UPDATE agents SET turns = turns + 1, heartbeat_at = ? WHERE task_id = ?",
             {I(NowMs()), task_id});
    return true;
  });
}

bool OfficeStore::FinishLease(const std::string& task_id, const std::string& lease_id,
                              const std::string& state, const std::string& result) {
  return Transaction([&] {
    const auto task = db_.QueryOne(
        "SELECT * FROM tasks WHERE id = ? AND lease_id = ? AND state = 'leased'",
        {task_id, lease_id});
    if (!task) {
      return false;
    }
    SetTaskStateLocked(*task, state, result);
    // A task that waits for a tool action or an answer does not keep its
    // agent: the agent takes the next task. The task keeps its owner, so the
    // same agent continues it when it is free.
    const auto owner = task->at("owner").get<std::string>();
    SetAgentLocked(owner, "idle", std::nullopt, "agent:" + owner);
    return true;
  });
}

int OfficeStore::ReapExpiredLeases() {
  return Transaction([&] {
    int count = 0;
    // The application of an expired lease stopped: nobody would take the turn.
    for (const auto& task :
         db_.Query("SELECT * FROM tasks WHERE kind = 'app' AND state = 'leased' AND "
                   "lease_until < ?",
                   {I(NowMs())})) {
      SetTaskStateLocked(task, "failed", "The application did not renew the lease.");
      const auto owner = task.at("owner").get<std::string>();
      SetAgentLocked(owner, "idle", std::nullopt, "agent:" + owner);
      ++count;
    }
    for (const auto& task :
         db_.Query("SELECT * FROM tasks WHERE kind = 'app' AND state = 'ready' AND seen_at < ?",
                   {I(NowMs() - kAppTaskWaitTimeoutMs)})) {
      SetTaskStateLocked(task, "cancelled", "The application stopped waiting.");
      ++count;
    }
    // An application makes many calls; an ended one stays for one day.
    db_.Exec("DELETE FROM tasks WHERE kind = 'app' AND state IN ('done', 'failed', 'cancelled') "
             "AND updated_at < ?",
             {I(NowMs() - kEndedAppTaskKeepMs)});
    for (const auto& task :
         db_.Query("SELECT * FROM tasks WHERE kind = 'goal' AND state = 'leased' AND "
                   "lease_until < ?",
                   {I(NowMs())})) {
      SetTaskStateLocked(task, "ready");
      if (task.at("owner").is_string()) {
        const auto owner = task.at("owner").get<std::string>();
        SetAgentLocked(owner, "stopped", std::nullopt, "agent:" + owner);
        AppendEventLocked("lease_expired", {{"task_id", task.at("id")},
                                            {"agent_id", owner},
                                            {"goal_id", task.at("goal_id")}});
      }
      ++count;
    }
    return count;
  });
}

std::optional<json> OfficeStore::TaskLocked(const std::string& id) {
  auto row = db_.QueryOne("SELECT * FROM tasks WHERE id = ?", {id});
  if (!row) {
    return std::nullopt;
  }
  return Decode(std::move(*row));
}

std::optional<json> OfficeStore::Task(const std::string& id) {
  std::lock_guard lock(mutex_);
  return TaskLocked(id);
}

json OfficeStore::CreateAppTask(const std::string& role, const std::string& title,
                                const std::string& origin) {
  return Transaction([&] {
    const auto row = db_.QueryOne("SELECT approved FROM roles WHERE name = ?", {role});
    if (!row || row->at("approved").get<int>() <= 0) {
      throw std::invalid_argument("role '" + role + "' is not an approved role of the office");
    }
    const auto id = NextIdLocked("task");
    const auto now = NowMs();
    const auto clipped = Clip(title, 200);
    const auto seq = AppendEventLocked("task", {{"id", id},
                                                {"goal_id", ""},
                                                {"state", "ready"},
                                                {"title", clipped},
                                                {"role", role},
                                                {"kind", "app"},
                                                {"origin", origin}});
    db_.Exec("INSERT INTO tasks(id, goal_id, key, title, goal, acceptance, role, depends_on_json, "
             "state, kind, origin, seen_at, changed_seq, created_at, updated_at) "
             "VALUES(?, '', 'app', ?, '', '', ?, '[]', 'ready', 'app', ?, ?, ?, ?, ?)",
             {id, clipped, role, origin, I(now), I(seq), I(now), I(now)});
    return *TaskLocked(id);
  });
}

std::optional<json> OfficeStore::WaitAppTask(const std::string& id, int wait_ms) {
  std::unique_lock lock(mutex_);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
  for (;;) {
    db_.Exec("UPDATE tasks SET seen_at = ? WHERE id = ? AND kind = 'app'", {I(NowMs()), id});
    auto task = TaskLocked(id);
    if (!task || task->at("kind") != "app") {
      return std::nullopt;
    }
    if (task->at("state") != "ready" || std::chrono::steady_clock::now() >= deadline) {
      task->erase("history");
      return task;
    }
    events_changed_.wait_until(lock, deadline);
  }
}

bool OfficeStore::FinishAppTask(const std::string& id, const std::string& lease_id, bool ok,
                                const std::string& reason) {
  {
    std::lock_guard lock(mutex_);
    const auto row = db_.QueryOne("SELECT kind FROM tasks WHERE id = ?", {id});
    if (!row || row->at("kind") != "app") {
      return false;
    }
  }
  return FinishLease(id, lease_id, ok ? "done" : "failed", Clip(reason, 200));
}

bool OfficeStore::CancelAppTask(const std::string& id) {
  return Transaction([&] {
    const auto task = db_.QueryOne(
        "SELECT * FROM tasks WHERE id = ? AND kind = 'app' AND state IN ('ready', 'leased')",
        {id});
    if (!task) {
      return false;
    }
    SetTaskStateLocked(*task, "cancelled", "The application cancelled the task.");
    if (task->at("owner").is_string()) {
      const auto owner = task->at("owner").get<std::string>();
      const auto agent = AgentLocked(owner);
      if (agent && agent->at("task_id") == task->at("id")) {
        SetAgentLocked(owner, "idle", std::nullopt, "agent:" + owner);
      }
    }
    return true;
  });
}

json OfficeStore::AppTasks() {
  std::lock_guard lock(mutex_);
  json result = json::array();
  for (auto& row : db_.Query("SELECT * FROM tasks WHERE kind = 'app' AND "
                             "state IN ('ready', 'leased') ORDER BY created_at, id")) {
    auto task = Decode(std::move(row));
    task.erase("history");
    result.push_back(std::move(task));
  }
  return result;
}

int OfficeStore::LeasedAppTasks() {
  std::lock_guard lock(mutex_);
  const auto row =
      db_.QueryOne("SELECT COUNT(*) AS n FROM tasks WHERE kind = 'app' AND state = 'leased'");
  return row ? row->at("n").get<int>() : 0;
}

json OfficeStore::TaskCounts() {
  constexpr std::int64_t kDoneWindowMs = 24LL * 60 * 60 * 1000;
  std::lock_guard lock(mutex_);
  const auto row = db_.QueryOne(
      "SELECT (SELECT COUNT(*) FROM tasks WHERE state IN ('ready', 'waiting')) AS todo, "
      "(SELECT COUNT(*) FROM tasks WHERE state = 'leased') AS doing, "
      "(SELECT COUNT(*) FROM tasks WHERE state = 'done' AND updated_at >= ?) AS done",
      {I(NowMs() - kDoneWindowMs)});
  if (!row) {
    return json{{"todo", 0}, {"doing", 0}, {"done", 0}};
  }
  return json{{"todo", row->at("todo")}, {"doing", row->at("doing")}, {"done", row->at("done")}};
}

std::optional<json> OfficeStore::AgentLocked(const std::string& id) {
  auto row = db_.QueryOne(std::string(kAgentSelect) + " WHERE a.id = ?", {id});
  if (!row) {
    return std::nullopt;
  }
  return Decode(std::move(*row));
}

json OfficeStore::Agents() {
  std::lock_guard lock(mutex_);
  json result = json::array();
  for (auto& row : db_.Query(std::string(kAgentSelect) + " ORDER BY a.created_at, a.id")) {
    result.push_back(Decode(std::move(row)));
  }
  return result;
}

std::optional<json> OfficeStore::Agent(const std::string& id) {
  std::lock_guard lock(mutex_);
  auto agent = AgentLocked(id);
  if (!agent) {
    return std::nullopt;
  }
  (*agent)["messages"] = json::array();
  for (auto& row : db_.Query("SELECT * FROM messages WHERE sender = ? OR recipient = ? "
                             "ORDER BY id DESC LIMIT 20",
                             {id, id})) {
    (*agent)["messages"].push_back(Decode(std::move(row)));
  }
  if (agent->at("task_id").is_string()) {
    const auto task = TaskLocked(agent->at("task_id").get<std::string>());
    (*agent)["task"] = task ? *task : json(nullptr);
  }
  return agent;
}

std::optional<json> OfficeStore::AddAgent(const OfficeRosterRequest& request) {
  return Transaction([&]() -> std::optional<json> {
    const auto& role = request.role();
    std::optional<int> fixed_agents;
    if (!role.empty()) {
      // A role with fixed agents. A role whose runtime number went down to 0
      // is still such a role while its override stays.
      const auto row = db_.QueryOne(
          "SELECT r.agents, o.role AS overridden FROM roles r LEFT JOIN role_agents o ON "
          "o.role = r.name WHERE r.name = ? AND r.approved > 0",
          {role});
      if (!row || (row->at("agents").get<int>() <= 0 && row->at("overridden").is_null())) {
        throw std::invalid_argument("role '" + role +
                                    "' has no fixed agents: a new agent is universal or "
                                    "belongs to a role with fixed agents");
      }
      fixed_agents = row->at("agents").get<int>();
    }
    // The agents and the runtime profiles that have no agent yet.
    const auto roster = db_.QueryOne(
        "SELECT (SELECT COUNT(*) FROM agents) + (SELECT COUNT(*) FROM profiles p WHERE "
        "p.slot >= ? AND p.removed = 0 AND NOT EXISTS (SELECT 1 FROM agents a WHERE "
        "a.slot = p.slot)) AS n",
        {I(kFirstRuntimeSlot)});
    if (roster->at("n").get<int>() >= kMaxRosterAgents) {
      return std::nullopt;
    }
    const auto slot = NextRuntimeSlotLocked();
    const auto& overrides = request.overrides();
    db_.Exec("INSERT INTO profiles(slot, role, text, state, updated_at, source, overrides_json) "
             "VALUES(?, ?, ?, 'pending', ?, 'runtime', ?)",
             {I(slot), role, *request.text(), I(NowMs()),
              overrides.is_object() ? V(overrides.dump()) : V(nullptr)});
    AppendEventLocked("profile", {{"slot", slot}, {"state", "pending"}});
    if (fixed_agents) {
      SetRoleAgentsLocked(role, *fixed_agents + 1);
    }
    AppendEventLocked("roster", {{"op", "add"}, {"slot", slot}, {"role", role}});
    ReconcileAgentsLocked();
    const auto agent = db_.QueryOne("SELECT id FROM agents WHERE slot = ?", {I(slot)});
    return json{{"slot", slot},
                {"role", role},
                {"agent", agent ? json(*AgentLocked(agent->at("id").get<std::string>()))
                                : json(nullptr)}};
  });
}

std::optional<json> OfficeStore::UpdateAgent(const std::string& id,
                                             const OfficeRosterRequest& request) {
  return Transaction([&]() -> std::optional<json> {
    const auto agent = db_.QueryOne("SELECT slot FROM agents WHERE id = ?", {id});
    if (!agent) {
      return std::nullopt;
    }
    const auto slot = agent->at("slot");
    if (slot.is_null() ||
        !db_.QueryOne("SELECT slot FROM profiles WHERE slot = ?", {I(slot.get<std::int64_t>())})) {
      throw std::invalid_argument("agent '" + id + "' has no profile slot");
    }
    const auto now = NowMs();
    if (request.text()) {
      // The model interprets the new text; the configured entry no longer
      // changes this profile.
      db_.Exec("UPDATE profiles SET text = ?, state = 'pending', profile_json = NULL, "
               "error = '', attempts = 0, next_at = 0, source = 'runtime', updated_at = ? "
               "WHERE slot = ?",
               {*request.text(), I(now), I(slot.get<std::int64_t>())});
      AppendEventLocked("profile", {{"slot", slot}, {"state", "pending"}});
    }
    if (request.has_overrides()) {
      const auto& overrides = request.overrides();
      db_.Exec("UPDATE profiles SET overrides_json = ?, updated_at = ? WHERE slot = ?",
               {overrides.is_object() ? V(overrides.dump()) : V(nullptr), I(now),
                I(slot.get<std::int64_t>())});
    }
    AppendEventLocked("roster", {{"op", "update"}, {"id", id}});
    return AgentLocked(id);
  });
}

bool OfficeStore::RemoveAgent(const std::string& id) {
  return Transaction([&] {
    const auto agent = db_.QueryOne("SELECT * FROM agents WHERE id = ?", {id});
    if (!agent) {
      return false;
    }
    // The runner of a leased task loses its lease, so its later writes change
    // nothing. A goal task goes back to the board for another agent.
    for (auto task :
         db_.Query("SELECT * FROM tasks WHERE owner = ? AND state = 'leased'", {id})) {
      if (task.at("kind") == "app") {
        SetTaskStateLocked(task, "failed", "The agent left the office.");
        continue;
      }
      db_.Exec("UPDATE tasks SET owner = NULL WHERE id = ?", {task.at("id").get<std::string>()});
      task["owner"] = nullptr;
      SetTaskStateLocked(task, "ready");
    }
    // A waiting or returned task of the agent goes to the next free agent.
    db_.Exec("UPDATE tasks SET owner = NULL WHERE owner = ? AND state NOT IN "
             "('done', 'failed', 'blocked', 'cancelled')",
             {id});
    const auto slot = agent->at("slot");
    if (!slot.is_null()) {
      // The slot of an `office.agents` entry stays as removed, so the entry
      // does not start the agent again until its configured text changes. A
      // text of the office API goes back to the configured text for that
      // check. A runtime profile goes.
      if (slot.get<std::int64_t>() >= kFirstRuntimeSlot) {
        db_.Exec("DELETE FROM profiles WHERE slot = ?", {I(slot.get<std::int64_t>())});
      } else {
        db_.Exec("UPDATE profiles SET removed = 1, source = 'config', "
                 "text = COALESCE(config_text, text), updated_at = ? WHERE slot = ?",
                 {I(NowMs()), I(slot.get<std::int64_t>())});
      }
    }
    // A role with fixed agents keeps one agent less. An extra agent that
    // still worked after the number went down is not one of them.
    const auto home_role = agent->at("home_role").get<std::string>();
    if (!home_role.empty() && home_role != OfficeConfig::kUniversalRole) {
      const auto role = db_.QueryOne(
          "SELECT agents, (SELECT COUNT(*) FROM agents WHERE role = ?) AS present FROM roles "
          "WHERE name = ? AND agents > 0",
          {home_role, home_role});
      if (role && role->at("present").get<int>() <= role->at("agents").get<int>()) {
        SetRoleAgentsLocked(home_role, role->at("agents").get<int>() - 1);
      }
    }
    db_.Exec("DELETE FROM agents WHERE id = ?", {id});
    AppendEventLocked("agent", {{"id", id}, {"role", agent->at("role")}, {"removed", true}});
    AppendEventLocked("roster", {{"op", "remove"}, {"id", id}});
    return true;
  });
}

json OfficeStore::LimitOverrides() {
  std::lock_guard lock(mutex_);
  json result = json::object();
  for (const auto& row : db_.Query("SELECT name, value FROM limit_overrides ORDER BY name")) {
    result[row.at("name").get<std::string>()] = row.at("value");
  }
  return result;
}

void OfficeStore::SetLimitOverrides(const json& overrides) {
  static const std::map<std::string, int> kMaxValues{
      {"max_active_workers", kMaxActiveWorkersOverride},
      {"max_open_goals", kMaxOpenGoalsOverride}};
  if (!overrides.is_object()) {
    throw std::invalid_argument("the limits must be a JSON object");
  }
  for (const auto& [name, value] : overrides.items()) {
    const auto max = kMaxValues.find(name);
    if (max == kMaxValues.end()) {
      throw std::invalid_argument("limit '" + name + "' cannot change at runtime");
    }
    if (!value.is_null() && (!value.is_number_integer() || value.get<std::int64_t>() < 1 ||
                             value.get<std::int64_t>() > max->second)) {
      throw std::invalid_argument(name + " must be null or a number from 1 to " +
                                  std::to_string(max->second));
    }
  }
  Transaction([&] {
    std::int64_t changed = 0;
    for (const auto& [name, value] : overrides.items()) {
      if (value.is_null()) {
        changed += db_.Exec("DELETE FROM limit_overrides WHERE name = ?", {name});
      } else {
        changed += db_.Exec(
            "INSERT INTO limit_overrides(name, value, updated_at) VALUES(?, ?, ?) "
            "ON CONFLICT(name) DO UPDATE SET value = excluded.value, "
            "updated_at = excluded.updated_at WHERE value != excluded.value",
            {name, I(value.get<std::int64_t>()), I(NowMs())});
      }
    }
    if (changed > 0) {
      AppendEventLocked("limits", overrides);
    }
  });
}

int OfficeStore::OpenGoals() {
  std::lock_guard lock(mutex_);
  const auto row = db_.QueryOne(
      "SELECT COUNT(*) AS n FROM goals WHERE state NOT IN ('done', 'failed', 'cancelled')");
  return row ? row->at("n").get<int>() : 0;
}

void OfficeStore::SetAgentRoom(const std::string& id, const std::string& room) {
  Transaction([&] {
    const auto agent = AgentLocked(id);
    if (!agent || agent->at("room") == room) {
      return;
    }
    db_.Exec("UPDATE agents SET room = ?, heartbeat_at = ? WHERE id = ?",
             {room, I(NowMs()), id});
    AppendEventLocked("agent", {{"id", id},
                                {"state", agent->at("state")},
                                {"task_id", agent->at("task_id")},
                                {"room", room},
                                {"role", agent->at("role")}});
  });
}

void OfficeStore::AddAgentTokens(const std::string& id, std::int64_t tokens) {
  std::lock_guard lock(mutex_);
  db_.Exec("UPDATE agents SET tokens = tokens + ? WHERE id = ?", {I(tokens), id});
}

void OfficeStore::SetOrchestrator(const std::string& state, const std::string& room,
                                  const std::string& goal_id) {
  Transaction([&] {
    const json value{{"state", state}, {"room", room}, {"goal_id", goal_id}};
    db_.Exec("INSERT INTO meta(key, value) VALUES('orchestrator', ?) "
             "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
             {value.dump()});
    AppendEventLocked("orchestrator", value);
  });
}

json OfficeStore::Orchestrator() {
  std::lock_guard lock(mutex_);
  const auto row = db_.QueryOne("SELECT value FROM meta WHERE key = 'orchestrator'");
  return row ? json::parse(row->at("value").get<std::string>())
             : json{{"state", "idle"}, {"room", "orchestrator"}, {"goal_id", ""}};
}

OfficeMessageResult OfficeStore::PostMessage(const std::string& goal_id,
                                             const std::string& task_id,
                                             const std::string& sender,
                                             const std::string& recipient,
                                             const std::string& kind, const std::string& text,
                                             const OfficeConfig::Limits& limits) {
  return Transaction([&]() -> OfficeMessageResult {
    if (recipient != "orchestrator" && !AgentLocked(recipient)) {
      return {false, "There is no agent '" + recipient + "'."};
    }
    // The runner of a removed agent can still finish its model call.
    if (sender != "orchestrator" && !AgentLocked(sender)) {
      return {false, "The agent '" + sender + "' left the office."};
    }
    if (recipient == sender) {
      return {false, "An agent cannot send a message to itself."};
    }
    const auto per_task = db_.QueryOne(
        "SELECT COUNT(*) AS n FROM messages WHERE task_id = ? AND sender = ?", {task_id, sender});
    if (per_task && per_task->at("n").get<int>() >= limits.max_messages_per_task) {
      return {false, "The task used its message limit."};
    }
    if (recipient != "orchestrator" && sender != "orchestrator") {
      // A loop: two agents exchange many messages and no task of the goal
      // changes its state.
      const auto last_change = db_.QueryOne(
          "SELECT COALESCE(MAX(changed_seq), 0) AS seq FROM tasks WHERE goal_id = ?", {goal_id});
      const auto pair = db_.QueryOne(
          "SELECT COUNT(*) AS n FROM messages WHERE goal_id = ? AND event_seq > ? AND "
          "((sender = ? AND recipient = ?) OR (sender = ? AND recipient = ?))",
          {goal_id, I(last_change->at("seq").get<std::int64_t>()), sender, recipient, recipient,
           sender});
      if (pair && pair->at("n").get<int>() + 1 > limits.loop_message_limit) {
        AppendEventLocked("loop", {{"goal_id", goal_id},
                                   {"agents", {sender, recipient}},
                                   {"messages", pair->at("n")}});
        for (const auto& task : db_.Query(
                 "SELECT * FROM tasks WHERE goal_id = ? AND owner IN (?, ?) AND state NOT IN "
                 "('done', 'failed', 'blocked', 'cancelled')",
                 {goal_id, sender, recipient})) {
          SetTaskStateLocked(task, "blocked",
                             "Message loop: the agents sent many messages without progress.");
          const auto owner = task.at("owner").get<std::string>();
          SetAgentLocked(owner, "idle", std::nullopt, "agent:" + owner);
        }
        return {false, "Message loop detected. The tasks are blocked."};
      }
    }
    const auto clipped = Clip(text, static_cast<std::size_t>(limits.max_message_chars));
    const auto seq = AppendEventLocked("message", {{"goal_id", goal_id},
                                                   {"task_id", task_id},
                                                   {"from", sender},
                                                   {"to", recipient},
                                                   {"kind", kind},
                                                   {"text", clipped}});
    db_.Exec("INSERT INTO messages(goal_id, task_id, sender, recipient, kind, text, event_seq, "
             "created_at) VALUES(?, ?, ?, ?, ?, ?, ?, ?)",
             {goal_id, task_id, sender, recipient, kind, clipped, I(seq), I(NowMs())});
    return {true, ""};
  });
}

json OfficeStore::TakeMailbox(const std::string& agent_id) {
  return Transaction([&] {
    json result = json::array();
    std::int64_t last = 0;
    for (auto& row : db_.Query("SELECT * FROM messages WHERE recipient = ? AND read_at IS NULL "
                               "ORDER BY id LIMIT 20",
                               {agent_id})) {
      last = row.at("id").get<std::int64_t>();
      result.push_back(Decode(std::move(row)));
    }
    db_.Exec("UPDATE messages SET read_at = ? WHERE recipient = ? AND read_at IS NULL AND id <= ?",
             {I(NowMs()), agent_id, I(last)});
    return result;
  });
}

void OfficeStore::MarkQuestionsAnswered(const std::string& task_id) {
  std::lock_guard lock(mutex_);
  db_.Exec("UPDATE messages SET handled = 1 WHERE task_id = ? AND recipient = 'orchestrator' "
           "AND kind = 'question' AND handled = 0",
           {task_id});
}

json OfficeStore::CreateAction(const json& task, const std::string& agent_id,
                               const std::string& tool, const std::string& effect,
                               const json& arguments, const std::string& state,
                               const std::string& reason, const std::string& policy) {
  return Transaction([&]() -> json {
    // The runner of a removed agent can still finish its model call: its
    // actions are not written.
    if (!AgentLocked(agent_id)) {
      return nullptr;
    }
    const auto id = NextIdLocked("action");
    const auto now = NowMs();
    const std::string executor = OfficeReflectionCatalog::IsOfficeTool(tool) ? "office" : "app";
    db_.Exec("INSERT INTO actions(id, goal_id, task_id, agent_id, tool, effect, arguments_json, "
             "state, reason, policy, created_at, updated_at, executor) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
             {id, task.at("goal_id").get<std::string>(), task.at("id").get<std::string>(),
              agent_id, tool, effect, arguments.dump(), state, reason, policy, I(now), I(now),
              executor});
    AppendEventLocked("action", {{"id", id},
                                 {"goal_id", task.at("goal_id")},
                                 {"task_id", task.at("id")},
                                 {"agent_id", agent_id},
                                 {"tool", tool},
                                 {"effect", effect},
                                 {"arguments", arguments},
                                 {"state", state},
                                 {"reason", reason},
                                 {"policy", policy}});
    return Decode(*db_.QueryOne("SELECT * FROM actions WHERE id = ?", {id}));
  });
}

json OfficeStore::Actions(const std::string& state, int limit) {
  std::lock_guard lock(mutex_);
  json result = json::array();
  auto rows =
      state.empty()
          ? db_.Query("SELECT * FROM actions ORDER BY created_at DESC LIMIT ?", {I(limit)})
          : db_.Query("SELECT * FROM actions WHERE state = ? AND (state != 'approved' OR "
                      "executor = 'app') ORDER BY created_at LIMIT ?",
                      {state, I(limit)});
  for (auto& row : rows) {
    auto action = Decode(std::move(row));
    // A list gives the short copy of a large result, as the events do.
    if (const auto stored = action.find("result");
        stored != action.end() && stored->dump().size() > kMaxEventResultChars) {
      *stored = Clip(stored->dump(), kMaxEventResultChars);
    }
    result.push_back(std::move(action));
  }
  return result;
}

std::optional<json> OfficeStore::Action(const std::string& id) {
  std::lock_guard lock(mutex_);
  auto row = db_.QueryOne("SELECT * FROM actions WHERE id = ?", {id});
  if (!row) {
    return std::nullopt;
  }
  return Decode(std::move(*row));
}

json OfficeStore::TaskActions(const std::string& task_id) {
  std::lock_guard lock(mutex_);
  json result = json::array();
  for (auto& row :
       db_.Query("SELECT * FROM actions WHERE task_id = ? ORDER BY created_at", {task_id})) {
    result.push_back(Decode(std::move(row)));
  }
  return result;
}

bool OfficeStore::HasOpenActions(const std::string& task_id) {
  std::lock_guard lock(mutex_);
  return db_
      .QueryOne("SELECT id FROM actions WHERE task_id = ? AND "
                "state IN ('approved', 'checking', 'awaiting_user') LIMIT 1",
                {task_id})
      .has_value();
}

bool OfficeStore::CompleteAction(const std::string& id, bool ok, const json& result,
                                 const std::string& executor) {
  const auto completed = Transaction([&] {
    const auto action = db_.QueryOne("SELECT * FROM actions WHERE id = ?", {id});
    if (!action || action->at("state") != "approved" || action->at("executor") != executor) {
      return false;
    }
    // The action keeps the full result, so an agent can read it in parts; the
    // event for the views gets a short copy.
    auto text = result.dump();
    if (text.size() > kMaxActionResultChars) {
      text = json(Clip(text, kMaxActionResultChars)).dump();
    }
    auto event_text = text;
    if (event_text.size() > kMaxEventResultChars) {
      event_text = json(Clip(event_text, kMaxEventResultChars)).dump();
    }
    const std::string state = ok ? "done" : "failed";
    db_.Exec("UPDATE actions SET state = ?, result_json = ?, updated_at = ? WHERE id = ?",
             {state, text, I(NowMs()), id});
    AppendEventLocked("action", {{"id", id},
                                 {"goal_id", action->at("goal_id")},
                                 {"task_id", action->at("task_id")},
                                 {"agent_id", action->at("agent_id")},
                                 {"tool", action->at("tool")},
                                 {"effect", action->at("effect")},
                                 {"state", state},
                                 {"result", json::parse(event_text, nullptr, false)}});
    return true;
  });
  if (completed) {
    RefreshTasks();
  }
  return completed;
}

std::optional<json> OfficeStore::NextOfficeAction() {
  std::lock_guard lock(mutex_);
  auto row = db_.QueryOne(
      "SELECT * FROM actions WHERE executor = 'office' AND state = 'approved' AND "
      "next_run_at <= ? ORDER BY next_run_at, created_at LIMIT 1",
      {I(NowMs())});
  if (!row) {
    return std::nullopt;
  }
  return Decode(std::move(*row));
}

void OfficeStore::DeferOfficeAction(const std::string& id, const json& executor_state,
                                    std::int64_t delay_ms) {
  std::lock_guard lock(mutex_);
  const auto now = NowMs();
  // updated_at changes too, so a running office action does not expire.
  db_.Exec("UPDATE actions SET executor_state_json = ?, next_run_at = ?, updated_at = ? "
           "WHERE id = ? AND state = 'approved' AND executor = 'office'",
           {executor_state.dump(), I(now + delay_ms), I(now), id});
}

void OfficeStore::SetActionState(const std::string& id, const std::string& state,
                                 const std::string& reason, const std::string& policy) {
  Transaction([&] {
    const auto action = db_.QueryOne("SELECT * FROM actions WHERE id = ?", {id});
    if (!action) {
      return;
    }
    const auto applied_policy = policy.empty() ? action->at("policy").get<std::string>() : policy;
    db_.Exec("UPDATE actions SET state = ?, reason = ?, policy = ?, updated_at = ? WHERE id = ?",
             {state, reason, applied_policy, I(NowMs()), id});
    AppendEventLocked("action", {{"id", id},
                                 {"goal_id", action->at("goal_id")},
                                 {"task_id", action->at("task_id")},
                                 {"agent_id", action->at("agent_id")},
                                 {"tool", action->at("tool")},
                                 {"effect", action->at("effect")},
                                 {"state", state},
                                 {"reason", reason},
                                 {"policy", applied_policy}});
  });
  RefreshTasks();
}

void OfficeStore::CountActionFailure(const std::string& id) {
  std::lock_guard lock(mutex_);
  db_.Exec("UPDATE actions SET failures = failures + 1 WHERE id = ?", {id});
}

int OfficeStore::ExpireActions(std::int64_t max_age_ms) {
  const int count = Transaction([&] {
    int expired = 0;
    for (const auto& action :
         db_.Query("SELECT * FROM actions WHERE state = 'approved' AND updated_at < ?",
                   {I(NowMs() - max_age_ms)})) {
      const std::string reason = action.value("executor", std::string("app")) == "office"
                                     ? "The office did not finish the action in time."
                                     : "No application ran the action in time.";
      db_.Exec("UPDATE actions SET state = 'failed', reason = ?, updated_at = ? WHERE id = ?",
               {reason, I(NowMs()), action.at("id").get<std::string>()});
      AppendEventLocked("action", {{"id", action.at("id")},
                                   {"goal_id", action.at("goal_id")},
                                   {"task_id", action.at("task_id")},
                                   {"agent_id", action.at("agent_id")},
                                   {"tool", action.at("tool")},
                                   {"effect", action.at("effect")},
                                   {"state", "failed"},
                                   {"reason", reason}});
      ++expired;
    }
    return expired;
  });
  if (count > 0) {
    RefreshTasks();
  }
  return count;
}

json OfficeStore::CreateApproval(const std::string& kind, const std::string& ref_id,
                                 const std::string& goal_id, const std::string& summary,
                                 const std::string& check_reason) {
  return Transaction([&] {
    const auto id = NextIdLocked("approval");
    db_.Exec("INSERT INTO approvals(id, kind, ref_id, goal_id, summary, check_reason, state, "
             "created_at) VALUES(?, ?, ?, ?, ?, ?, 'pending', ?)",
             {id, kind, ref_id, goal_id, summary, check_reason, I(NowMs())});
    AppendEventLocked("approval", {{"id", id},
                                   {"kind", kind},
                                   {"ref_id", ref_id},
                                   {"goal_id", goal_id},
                                   {"state", "pending"},
                                   {"summary", summary},
                                   {"check_reason", check_reason}});
    MarkGoalWaitingLocked(goal_id);
    return Decode(*db_.QueryOne("SELECT * FROM approvals WHERE id = ?", {id}));
  });
}

json OfficeStore::Approvals(bool pending_only) {
  std::lock_guard lock(mutex_);
  json result = json::array();
  auto rows =
      pending_only
          ? db_.Query("SELECT * FROM approvals WHERE state = 'pending' ORDER BY created_at")
          : db_.Query("SELECT * FROM approvals ORDER BY created_at DESC LIMIT 100");
  for (auto& row : rows) {
    result.push_back(Decode(std::move(row)));
  }
  return result;
}

void OfficeStore::SettleApprovalLocked(const json& approval, const std::string& state,
                                       const std::string& decided_by) {
  const auto id = approval.at("id").get<std::string>();
  const bool approve = state == "approved";
  db_.Exec("UPDATE approvals SET state = ?, decided_at = ?, decided_by = ? WHERE id = ?",
           {state, I(NowMs()), decided_by, id});
  const auto ref_id = approval.at("ref_id").get<std::string>();
  if (approval.at("kind") == "role") {
    db_.Exec("UPDATE roles SET approved = ? WHERE name = ?", {I(approve ? 1 : -1), ref_id});
  } else {
    const auto action = db_.QueryOne("SELECT * FROM actions WHERE id = ?", {ref_id});
    if (action && action->at("state") == "awaiting_user") {
      const std::string action_state = approve ? "approved" : "refused";
      const bool expired = state == "expired";
      const std::string reason =
          approve   ? ""
          : expired ? "No answer of the user in time: the approval expired."
                    : "The user rejected the action.";
      const std::string policy = expired ? "approval expired" : "user approval";
      db_.Exec("UPDATE actions SET state = ?, reason = ?, policy = ?, updated_at = ? WHERE id = ?",
               {action_state, reason, policy, I(NowMs()), ref_id});
      AppendEventLocked("action", {{"id", ref_id},
                                   {"goal_id", action->at("goal_id")},
                                   {"task_id", action->at("task_id")},
                                   {"agent_id", action->at("agent_id")},
                                   {"tool", action->at("tool")},
                                   {"effect", action->at("effect")},
                                   {"state", action_state},
                                   {"reason", reason},
                                   {"policy", policy}});
    }
  }
  json event{{"id", id},
             {"kind", approval.at("kind")},
             {"ref_id", ref_id},
             {"goal_id", approval.at("goal_id")},
             {"state", state}};
  if (!decided_by.empty()) {
    event["decided_by"] = decided_by;
  }
  AppendEventLocked("approval", event);
  if (approval.at("goal_id").is_string()) {
    ResumeGoalAfterApprovalLocked(approval.at("goal_id").get<std::string>());
  }
}

json OfficeStore::DecideApproval(const std::string& id, const std::string& decision,
                                 const std::string& decided_by) {
  if (decision != "approve" && decision != "reject") {
    throw std::invalid_argument("decision must be approve or reject");
  }
  auto approval = Transaction([&]() -> json {
    const auto row = db_.QueryOne("SELECT * FROM approvals WHERE id = ?", {id});
    if (!row || row->at("state") != "pending") {
      return nullptr;
    }
    SettleApprovalLocked(*row, decision == "approve" ? "approved" : "rejected", decided_by);
    return Decode(*db_.QueryOne("SELECT * FROM approvals WHERE id = ?", {id}));
  });
  RefreshTasks();
  return approval;
}

int OfficeStore::ExpireApprovals(std::int64_t max_age_ms) {
  const int count = Transaction([&] {
    int expired = 0;
    for (const auto& approval :
         db_.Query("SELECT * FROM approvals WHERE state = 'pending' AND created_at < ?",
                   {I(NowMs() - max_age_ms)})) {
      SettleApprovalLocked(approval, "expired", "expiry");
      ++expired;
    }
    return expired;
  });
  if (count > 0) {
    RefreshTasks();
  }
  return count;
}

std::optional<json> OfficeStore::NextOrchestratorJob() {
  std::lock_guard lock(mutex_);
  if (auto action = db_.QueryOne(
          "SELECT a.* FROM actions a JOIN goals g ON g.id = a.goal_id WHERE a.state = 'checking' "
          "AND g.state NOT IN ('done', 'failed', 'cancelled') ORDER BY a.created_at LIMIT 1")) {
    return json{{"kind", "check"}, {"action", Decode(std::move(*action))}};
  }
  if (auto question = db_.QueryOne(
          "SELECT m.* FROM messages m JOIN goals g ON g.id = m.goal_id WHERE "
          "m.recipient = 'orchestrator' AND m.kind = 'question' AND m.handled = 0 AND "
          "g.state IN ('running', 'waiting_approval') ORDER BY m.id LIMIT 1")) {
    return json{{"kind", "question"}, {"message", Decode(std::move(*question))}};
  }
  if (auto goal = db_.QueryOne(
          "SELECT id FROM goals WHERE state = 'planning' ORDER BY created_at LIMIT 1")) {
    return json{{"kind", "plan"}, {"goal", GoalLocked(goal->at("id").get<std::string>())}};
  }
  if (auto goal = db_.QueryOne(
          "SELECT g.id FROM goals g WHERE g.state IN ('running', 'waiting_approval') AND "
          "NOT EXISTS ("
          "SELECT 1 FROM tasks t WHERE t.goal_id = g.id AND t.state NOT IN "
          "('done', 'failed', 'blocked', 'cancelled')) ORDER BY g.updated_at LIMIT 1")) {
    return json{{"kind", "merge"}, {"goal", GoalLocked(goal->at("id").get<std::string>())}};
  }
  return std::nullopt;
}

json OfficeStore::Events(std::int64_t after, int limit) {
  std::lock_guard lock(mutex_);
  json result = json::array();
  for (auto& row : db_.Query("SELECT * FROM events WHERE seq > ? ORDER BY seq LIMIT ?",
                             {I(after), I(limit)})) {
    result.push_back(Decode(std::move(row)));
  }
  return result;
}

naim::OfficeRuntimeSummary OfficeStore::Summary(const OfficeConfig* config) {
  std::lock_guard lock(mutex_);
  naim::OfficeRuntimeSummary summary;
  for (const auto& row : db_.Query("SELECT state, COUNT(*) AS n FROM agents GROUP BY state")) {
    const auto state = row.at("state").get<std::string>();
    const auto count = row.at("n").get<int>();
    summary.agents += count;
    if (state == "working") {
      summary.working += count;
    } else if (state == "waiting") {
      summary.waiting += count;
    } else if (state == "idle") {
      summary.idle += count;
    } else if (state == "stopped") {
      summary.stopped += count;
    }
  }
  const auto count = [&](const std::string& sql) {
    const auto row = db_.QueryOne(sql);
    return row ? row->at("n").get<int>() : 0;
  };
  summary.pending_approvals =
      count("SELECT COUNT(*) AS n FROM approvals WHERE state = 'pending'");
  summary.open_questions = count("SELECT COUNT(*) AS n FROM goals WHERE state = 'needs_input'");
  summary.active_goals = count(
      "SELECT COUNT(*) AS n FROM goals WHERE state NOT IN ('done', 'failed', 'cancelled')");
  const auto text = [](const json& value) {
    return value.is_string() ? value.get<std::string>() : std::string();
  };
  for (const auto& row : db_.Query(
           "SELECT p.id, p.kind, p.summary, p.goal_id, p.created_at, a.tool, a.arguments_json "
           "FROM approvals p LEFT JOIN actions a ON p.kind = 'action' AND a.id = p.ref_id "
           "WHERE p.state = 'pending' ORDER BY p.created_at, p.rowid LIMIT ?",
           {I(naim::kOfficeInboxLimit)})) {
    naim::OfficeInboxItem item;
    item.kind = "approval";
    item.id = text(row.at("id"));
    item.approval_kind = text(row.at("kind"));
    item.tool = text(row.at("tool"));
    item.risk = item.approval_kind == "action" && config != nullptr
                    ? config->RiskOfTool(item.tool)
                    : "high";
    // The summary goes into the runtime status of each plane: long arguments
    // stay out. Without arguments no rule matches, so the item is signed alone.
    const auto arguments = text(row.at("arguments_json"));
    if (!arguments.empty() && arguments.size() <= kInboxArgumentsLimit) {
      item.arguments_json = arguments;
    }
    item.text = Clip(text(row.at("summary")), 1000);
    item.goal_id = text(row.at("goal_id"));
    item.created_at = row.at("created_at").get<std::int64_t>();
    summary.inbox.push_back(std::move(item));
  }
  for (const auto& row : db_.Query(
           "SELECT id, text, question, updated_at FROM goals WHERE state = 'needs_input' "
           "ORDER BY updated_at LIMIT ?",
           {I(naim::kOfficeInboxLimit)})) {
    naim::OfficeInboxItem item;
    item.kind = "question";
    item.id = text(row.at("id"));
    item.text = Clip(text(row.at("question")), 1000);
    item.goal_id = item.id;
    item.goal = Clip(text(row.at("text")), 200);
    item.created_at = row.at("updated_at").get<std::int64_t>();
    summary.inbox.push_back(std::move(item));
  }
  std::stable_sort(summary.inbox.begin(), summary.inbox.end(),
                   [](const auto& left, const auto& right) {
                     return left.created_at < right.created_at;
                   });
  if (summary.inbox.size() > static_cast<std::size_t>(naim::kOfficeInboxLimit)) {
    summary.inbox.resize(naim::kOfficeInboxLimit);
  }
  return summary;
}

std::int64_t OfficeStore::FirstSeq() {
  std::lock_guard lock(mutex_);
  const auto row = db_.QueryOne("SELECT COALESCE(MIN(seq), 0) AS seq FROM events");
  return row ? row->at("seq").get<std::int64_t>() : 0;
}

std::int64_t OfficeStore::LastSeq() {
  std::lock_guard lock(mutex_);
  const auto row = db_.QueryOne("SELECT COALESCE(MAX(seq), 0) AS seq FROM events");
  return row ? row->at("seq").get<std::int64_t>() : 0;
}

void OfficeStore::WaitForEvents(std::int64_t after, int wait_ms) {
  std::unique_lock lock(mutex_);
  events_changed_.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] {
    const auto row = db_.QueryOne("SELECT COALESCE(MAX(seq), 0) AS seq FROM events");
    return row && row->at("seq").get<std::int64_t>() > after;
  });
}

json OfficeStore::Log(int limit) {
  std::lock_guard lock(mutex_);
  json result = json::array();
  for (auto& row : db_.Query(
           "SELECT * FROM events WHERE kind IN ('message', 'action', 'approval', 'loop', 'goal', "
           "'lease_expired', 'roster', 'limits') ORDER BY seq DESC LIMIT ?",
           {I(limit)})) {
    result.push_back(Decode(std::move(row)));
  }
  std::reverse(result.begin(), result.end());
  return result;
}

void OfficeStore::Note(const std::string& kind, const json& payload) {
  Transaction([&] { AppendEventLocked(kind, payload); });
}

std::string OfficeStore::MetaValue(const std::string& key) {
  std::lock_guard lock(mutex_);
  const auto row = db_.QueryOne("SELECT value FROM meta WHERE key = ?", {key});
  return row ? row->at("value").get<std::string>() : std::string();
}

void OfficeStore::SetMetaValue(const std::string& key, const std::string& value) {
  std::lock_guard lock(mutex_);
  db_.Exec("INSERT INTO meta(key, value) VALUES(?, ?) "
           "ON CONFLICT(key) DO UPDATE SET value = excluded.value",
           {key, value});
}

}  // namespace naim::office

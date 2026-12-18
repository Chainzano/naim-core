#include "naim/control/notifications/email_service.h"
#include "naim/state/sqlite_statement.h"
#include "naim/control/notifications/mail.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <random>
#include <regex>
#include <sstream>
#include <string_view>
#include <vector>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;
std::int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
std::string Text(sqlite3_stmt *s, int column) {
  const auto *p = sqlite3_column_text(s, column);
  return p ? reinterpret_cast<const char *>(p) : "";
}
void Execute(sqlite3 *db, const std::string &sql) {
  if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
    throw std::runtime_error("email_storage_unavailable");
}
struct Transaction {
  sqlite3 *db;
  bool committed{};
  explicit Transaction(sqlite3 *db) : db(db) { Execute(db, "BEGIN IMMEDIATE"); }
  ~Transaction() {
    if (!committed)
      sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
  }
  void Commit() {
    Execute(db, "COMMIT");
    committed = true;
  }
};
int LastEvent(sqlite3 *db) {
  Statement q(db, "SELECT COALESCE(MAX(id),0) FROM event_log");
  q.StepRow();
  return sqlite3_column_int(q.raw(), 0);
}
std::string Nonce() {
  std::random_device random;
  std::ostringstream out;
  out << std::hex << random() << random() << random();
  return out.str();
}
Json Defaults() {
  return {{"email", ""},
          {"enabled", false},
          {"configured", false},
          {"event_types", Json::array({"*"})},
          {"severities", Json::array({"error", "critical"})},
          {"recoveries", true},
          {"revision", 0}};
}
bool Contains(const Json &list, const std::string &value) {
  return std::find(list.begin(), list.end(), value) != list.end();
}
void ValidateList(const Json &input, const char *key, bool severity) {
  if (!input.contains(key))
    return;
  const auto &values = input[key];
  if (!values.is_array() || values.size() > 256)
    throw std::invalid_argument("email_subscription_invalid");
  for (const auto &value : values) {
    if (!value.is_string())
      throw std::invalid_argument("email_subscription_invalid");
    const auto text = value.get<std::string>();
    if (severity
            ? !(text == "info" || text == "warning" || text == "error" ||
                text == "critical")
            : !std::regex_match(text, std::regex("[A-Za-z0-9_.*:-]{1,160}")))
      throw std::invalid_argument("email_subscription_invalid");
  }
}
void Enqueue(sqlite3 *db, int owner, const Json &settings,
             const std::string &id, const Json &event) {
  Statement q(db, "INSERT OR IGNORE INTO "
                  "notification_email_delivery(id,user_id,revision,recipient,"
                  "payload,status,attempts,next_attempt,created_at) "
                  "VALUES(?1,?2,?3,?4,?5,'pending',0,?6,?6)");
  q.BindText(1, id);
  q.BindInt(2, owner);
  q.BindInt(3, settings.value("revision", 0));
  q.BindText(4, settings.value("email", ""));
  q.BindText(5, event.dump());
  q.BindInt64(6, Now());
  q.StepDone();
}
std::string ProblemGroup(const Json &event) {
  const auto severity = event.value("severity", std::string{});
  if (severity != "warning" && severity != "error" && severity != "critical")
    return {};
  auto plane = event.value("plane", std::string{});
  // Proxy scopes end in a unique request ID, not another deployed service.
  if (event.value("type", std::string{}) == "runtime-request.failed" &&
      plane.starts_with("runtime-http-proxy:")) {
    const auto end = plane.rfind(':');
    if (end > std::string_view("runtime-http-proxy:").size())
      plane.resize(end);
  }
  return Json::array({event.value("type", std::string{}), severity, plane,
                      event.value("node", std::string{}),
                      event.value("worker", std::string{}),
                      event.value("summary", std::string{})})
      .dump();
}
struct ProblemDelivery {
  std::string id, status;
};
void CountProblem(sqlite3 *db, const ProblemDelivery &target, int owner,
                  std::int64_t count = 1) {
  if (target.status != "pending")
    return;
  Statement update(
      db, "UPDATE notification_email_delivery SET payload="
          "json_set(payload,'$.occurrence_count',MIN(2147483647,"
          "COALESCE(json_extract(payload,'$.occurrence_count'),1)+?3)) "
          "WHERE id=?1 AND user_id=?2 AND status='pending'");
  update.BindText(1, target.id);
  update.BindInt(2, owner);
  update.BindInt64(3, count);
  update.StepDone();
}
std::map<std::string, ProblemDelivery> PendingProblems(sqlite3 *db, int owner,
                                                       int revision) {
  std::map<std::string, ProblemDelivery> groups;
  std::vector<std::pair<ProblemDelivery, Json>> items;
  auto aliases = Json::object();
  {
    Statement rows(
        db, "SELECT id,payload,status FROM notification_email_delivery "
            "WHERE user_id=?1 AND revision=?2 AND "
            "(status IN('pending','sending') OR "
            "(status='delivered' AND "
            "COALESCE(json_extract(payload,'$.delivered_at'),created_at)>=?3)) "
            "ORDER BY CASE status WHEN 'delivered' THEN 0 WHEN "
            "'sending' THEN 1 ELSE 2 END,"
            "created_at,id");
    rows.BindInt(1, owner);
    rows.BindInt(2, revision);
    rows.BindInt64(3, Now() - 3600);
    while (rows.StepRow()) {
      items.push_back({{Text(rows.raw(), 0), Text(rows.raw(), 2)},
                       Json::parse(Text(rows.raw(), 1))});
    }
  }
  for (const auto &[item, event] : items) {
    const auto group = ProblemGroup(event);
    if (group.empty())
      continue;
    const auto [prior, inserted] = groups.try_emplace(group, item);
    if (inserted || item.status != "pending")
      continue;
    Statement cancel(db, "UPDATE notification_email_delivery SET "
                         "status='cancelled',last_error='repeated_problem' "
                         "WHERE id=?1 AND user_id=?2 AND status='pending'");
    cancel.BindText(1, item.id);
    cancel.BindInt(2, owner);
    cancel.StepDone();
    if (sqlite3_changes(db) != 1)
      continue;
    CountProblem(db, prior->second, owner,
                 event.value("occurrence_count", std::int64_t{1}));
    aliases[item.id] = prior->second.id;
  }
  // Reconcile references in two batches. Repeated JSON scans while holding
  // the write transaction would block unrelated queue and Training updates.
  if (!aliases.empty()) {
    const auto redirects = aliases.dump();
    Statement redirect(
        db,
        "UPDATE notification_email_problem AS p SET delivery_id="
        "(SELECT value FROM json_each(?1) WHERE key=p.delivery_id) "
        "WHERE user_id=?2 AND delivery_id IN(SELECT key FROM json_each(?1))");
    redirect.BindText(1, redirects);
    redirect.BindInt(2, owner);
    redirect.StepDone();
    Statement recovery(
        db, "UPDATE notification_email_delivery AS d SET payload="
            "json_set(payload,'$.recovery_of',(SELECT value FROM json_each(?1) "
            "WHERE key=json_extract(d.payload,'$.recovery_of'))) "
            "WHERE user_id=?2 AND status='pending' AND "
            "json_extract(payload,'$.recovery_of') IN(SELECT key FROM "
            "json_each(?1))");
    recovery.BindText(1, redirects);
    recovery.BindInt(2, owner);
    recovery.StepDone();
  }
  return groups;
}
} // namespace
std::filesystem::path EmailService::CredentialsFile() {
  const char *value = std::getenv("NAIM_NOTIFICATION_SMTP_FILE");
  return value && *value ? std::filesystem::path(value)
                         : std::filesystem::path{};
}
EmailService::EmailService(const std::string &path)
    : db_(nullptr, sqlite3_close) {
  sqlite3 *raw = nullptr;
  if (sqlite3_open_v2(path.c_str(), &raw,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                          SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    if (raw)
      sqlite3_close(raw);
    throw std::runtime_error("email_storage_unavailable");
  }
  db_.reset(raw);
  sqlite3_busy_timeout(raw, 10000);
  Execute(raw, R"SQL(
 CREATE TABLE IF NOT EXISTS notification_email_settings(user_id INTEGER PRIMARY KEY,document TEXT NOT NULL,cursor INTEGER NOT NULL);
 CREATE TABLE IF NOT EXISTS notification_email_delivery(id TEXT PRIMARY KEY,user_id INTEGER NOT NULL,revision INTEGER NOT NULL,recipient TEXT NOT NULL,payload TEXT NOT NULL,status TEXT NOT NULL,attempts INTEGER NOT NULL,next_attempt INTEGER NOT NULL,created_at INTEGER NOT NULL,last_error TEXT NOT NULL DEFAULT '');
 CREATE INDEX IF NOT EXISTS notification_email_due ON notification_email_delivery(status,next_attempt);
 CREATE INDEX IF NOT EXISTS notification_email_owner ON notification_email_delivery(user_id,created_at);
 CREATE TABLE IF NOT EXISTS notification_email_problem(user_id INTEGER NOT NULL,subject TEXT NOT NULL,delivery_id TEXT NOT NULL,PRIMARY KEY(user_id,subject));
 CREATE TABLE IF NOT EXISTS notification_email_transport(id INTEGER PRIMARY KEY CHECK(id=1),retry_at INTEGER NOT NULL,retry_step INTEGER NOT NULL CHECK(retry_step BETWEEN 0 AND 9));
 )SQL");
  Statement existing(db_.get(),
                     "SELECT 1 FROM notification_email_transport WHERE id=1");
  if (!existing.StepRow()) {
    Statement seed(
        db_.get(),
        "INSERT OR IGNORE INTO notification_email_transport "
        "SELECT "
        "1,COALESCE(MAX(next_attempt),0),MIN(COALESCE(MAX(attempts),0),9) "
        "FROM notification_email_delivery WHERE next_attempt>?1 AND "
        "(last_error "
        "IN('email_delivery_unavailable','email_transport_unavailable') "
        "OR (status='cancelled' AND attempts>0 AND "
        "last_error IN('repeated_problem','newer_run_progress')))");
    seed.BindInt64(1, Now());
    seed.StepDone();
  }
}
Json EmailService::Settings(int owner) const {
  Statement q(
      db_.get(),
      "SELECT document FROM notification_email_settings WHERE user_id=?1");
  q.BindInt(1, owner);
  auto result = q.StepRow() ? Json::parse(Text(q.raw(), 0)) : Defaults();
  result["transport_ready"] =
      !CredentialsFile().empty() &&
      std::filesystem::is_regular_file(CredentialsFile());
  return result;
}
Json EmailService::Configure(int owner, const Json &input) {
  if (!input.is_object())
    throw std::invalid_argument("email_settings_invalid");
  ValidateList(input, "event_types", false);
  ValidateList(input, "severities", true);
  for (const auto *key : {"enabled", "recoveries"})
    if (input.contains(key) && !input[key].is_boolean())
      throw std::invalid_argument("email_settings_invalid");
  if (input.contains("email") && !input["email"].is_string())
    throw std::invalid_argument("email_recipient_invalid");
  Transaction tx(db_.get());
  auto next = Settings(owner);
  const bool configured = next.value("configured", false);
  for (const auto *key :
       {"email", "event_types", "severities", "enabled", "recoveries"})
    if (input.contains(key))
      next[key] = input[key];
  const auto email = next.value("email", "");
  if (!email.empty() && !service_notifications::ValidAddress(email))
    throw std::invalid_argument("email_recipient_invalid");
  if (!configured && !input.contains("enabled"))
    next["enabled"] = !email.empty();
  if (next.value("enabled", false) &&
      (email.empty() || next["event_types"].empty() ||
       (next["severities"].empty() && !next.value("recoveries", false))))
    throw std::invalid_argument("email_subscription_empty");
  next.erase("transport_ready");
  next["configured"] = true;
  next["revision"] = next.value("revision", 0) + 1;
  Statement save(
      db_.get(),
      "INSERT INTO notification_email_settings(user_id,document,cursor) "
      "VALUES(?1,?2,?3) ON CONFLICT(user_id) DO UPDATE SET "
      "document=excluded.document,cursor=excluded.cursor");
  save.BindInt(1, owner);
  save.BindText(2, next.dump());
  save.BindInt(3, LastEvent(db_.get()));
  save.StepDone();
  Statement cancel(db_.get(),
                   "UPDATE notification_email_delivery SET status='cancelled' "
                   "WHERE user_id=?1 AND status IN('pending','sending')");
  cancel.BindInt(1, owner);
  cancel.StepDone();
  Statement clear(db_.get(),
                  "DELETE FROM notification_email_problem WHERE user_id=?1");
  clear.BindInt(1, owner);
  clear.StepDone();
  tx.Commit();
  return Settings(owner);
}
Json EmailService::Catalog() const {
  Json items = Json::array();
  Statement q(db_.get(), "SELECT DISTINCT category,event_type FROM event_log "
                         "ORDER BY category,event_type LIMIT 256");
  while (q.StepRow())
    items.push_back({{"id", Text(q.raw(), 0) + "." + Text(q.raw(), 1)},
                     {"category", Text(q.raw(), 0)},
                     {"type", Text(q.raw(), 1)}});
  return {
      {"items", items},
      {"severities", Json::array({"info", "warning", "error", "critical"})}};
}
Json EmailService::Deliveries(int owner) const {
  Json items = Json::array();
  Statement q(db_.get(),
              "SELECT id,status,attempts,created_at,last_error,payload FROM "
              "notification_email_delivery WHERE user_id=?1 ORDER BY "
              "created_at DESC,id DESC LIMIT 100");
  q.BindInt(1, owner);
  while (q.StepRow()) {
    auto event = Json::parse(Text(q.raw(), 5));
    items.push_back({{"id", Text(q.raw(), 0)},
                     {"status", Text(q.raw(), 1)},
                     {"attempts", sqlite3_column_int(q.raw(), 2)},
                     {"created_unix", sqlite3_column_int64(q.raw(), 3)},
                     {"last_error", Text(q.raw(), 4)},
                     {"title", event.value("title", "")}});
  }
  return {{"items", items}};
}
Json EmailService::Test(int owner) {
  Transaction tx(db_.get());
  auto settings = Settings(owner);
  if (!service_notifications::ValidAddress(settings.value("email", "")))
    throw std::invalid_argument("email_recipient_required");
  Statement recent(db_.get(),
                   "SELECT COUNT(*) FROM notification_email_delivery WHERE "
                   "user_id=?1 AND id LIKE 'naim-test-%' AND created_at>?2");
  recent.BindInt(1, owner);
  recent.BindInt64(2, Now() - 60);
  recent.StepRow();
  if (sqlite3_column_int(recent.raw(), 0) > 0)
    throw std::invalid_argument("email_test_rate_limited");
  const auto id = "naim-test-" + std::to_string(owner) + "-" + Nonce();
  Enqueue(db_.get(), owner, settings, id,
          {{"title", "Notification test"},
           {"summary",
            "Your personal email notification destination is configured. This "
            "message contains no production event data."},
           {"type", "test"},
           {"severity", "info"}});
  tx.Commit();
  return {{"status", "queued"}, {"delivery_id", id}};
}
void EmailService::Collect() {
  Transaction tx(db_.get());
  Statement users(
      db_.get(),
      "SELECT s.user_id,s.document,s.cursor FROM notification_email_settings s "
      "JOIN users u ON u.id=s.user_id WHERE u.role IN('admin','user','training_operator')");
  while (users.StepRow()) {
    const int owner = sqlite3_column_int(users.raw(), 0);
    const auto settings = Json::parse(Text(users.raw(), 1));
    if (!settings.value("enabled", false))
      continue;
    auto problems =
        PendingProblems(db_.get(), owner, settings.value("revision", 0));
    int cursor = sqlite3_column_int(users.raw(), 2);
    Statement events(
        db_.get(),
        "SELECT "
        "id,category,event_type,severity,message,created_at,plane_name,node_"
        "name,worker_name FROM event_log WHERE id>?1 ORDER BY id LIMIT 500");
    events.BindInt(1, cursor);
    while (events.StepRow()) {
      cursor = sqlite3_column_int(events.raw(), 0);
      const auto category = Text(events.raw(), 1), type = Text(events.raw(), 2),
                 severity = Text(events.raw(), 3);
      const auto subject = category + "|" + Text(events.raw(), 6) + "|" +
                           Text(events.raw(), 7) + "|" + Text(events.raw(), 8);
      bool run_selected = false;
      if (category == "training") {
        // A run subscription includes completion even when the global severity
        // filter selects errors only. The saved address and global off switch
        // apply.
        Statement exists(db_.get(),
                         "SELECT 1 FROM sqlite_master WHERE type='table' AND "
                         "name='model_training_runs'");
        if (exists.StepRow()) {
          Statement run(
              db_.get(),
              "SELECT payload_json FROM model_training_runs WHERE id=?1");
          run.BindText(1, Text(events.raw(), 6));
          if (run.StepRow()) {
            const auto document = Json::parse(Text(run.raw(), 0));
            const auto subscription =
                document.value("notifications", Json::object());
            if (!subscription.empty()) {
              if (!subscription.value("enabled", false) ||
                  (subscription.contains("user_id") &&
                   subscription.at("user_id") != owner))
                continue;
              run_selected =
                  Contains(subscription.value("events", Json::array()), type);
              if (!run_selected)
                continue;
            }
          }
        }
      }
      const auto types = settings.at("event_types");
      if (!run_selected && !Contains(types, "*") &&
          !Contains(types, category + "." + type))
        continue;
      bool selected =
          run_selected || Contains(settings.at("severities"), severity);
      const bool problem = severity == "error" || severity == "critical" ||
                           severity == "warning";
      const bool recovered = type == "recovered" || type == "restored" ||
                             type == "healthy" || type == "online" ||
                             type == "applied" || type == "completed" ||
                             type == "ready";
      std::string recovery_of;
      if (recovered && settings.value("recoveries", true)) {
        Statement prior(db_.get(),
                        "SELECT delivery_id FROM notification_email_problem "
                        "WHERE user_id=?1 AND subject=?2");
        prior.BindInt(1, owner);
        prior.BindText(2, subject);
        if (prior.StepRow()) {
          selected = true;
          recovery_of = Text(prior.raw(), 0);
          Statement clear(db_.get(), "DELETE FROM notification_email_problem "
                                     "WHERE user_id=?1 AND subject=?2");
          clear.BindInt(1, owner);
          clear.BindText(2, subject);
          clear.StepDone();
        }
      }
      if (!selected)
        continue;
      Json event{
          {"title", category + ": " + type}, {"summary", Text(events.raw(), 4)},
          {"type", category + "." + type},   {"severity", severity},
          {"time", Text(events.raw(), 5)},   {"plane", Text(events.raw(), 6)},
          {"node", Text(events.raw(), 7)},   {"worker", Text(events.raw(), 8)}};
      if (category == "training") {
        const auto run_id = Text(events.raw(), 6);
        event["run"] = run_id;
        const char *base = std::getenv("NAIM_PUBLIC_URL");
        if (base && std::string(base).starts_with("https://")) {
          std::string root(base);
          while (root.ends_with('/'))
            root.pop_back();
          event["run_url"] = root + "/training?run=" + run_id;
        }
      }
      const auto delivery_id = "naim-event-" + std::to_string(owner) + "-" +
                               std::to_string(cursor) + "-" +
                               std::to_string(settings.value("revision", 0));
      if (!recovery_of.empty())
        event["recovery_of"] = recovery_of;
      const auto group = ProblemGroup(event);
      if (!group.empty()) {
        if (const auto prior = problems.find(group); prior != problems.end()) {
          CountProblem(db_.get(), prior->second, owner);
          continue;
        }
        problems.emplace(group, ProblemDelivery{delivery_id, "pending"});
      }
      Enqueue(db_.get(), owner, settings, delivery_id, event);
      if (problem) {
        Statement mark(
            db_.get(),
            "INSERT OR IGNORE INTO "
            "notification_email_problem(user_id,subject,delivery_id) "
            "VALUES(?1,?2,?3)");
        mark.BindInt(1, owner);
        mark.BindText(2, subject);
        mark.BindText(3, delivery_id);
        mark.StepDone();
      }
    }
    Statement advance(
        db_.get(),
        "UPDATE notification_email_settings SET cursor=?2 WHERE user_id=?1");
    advance.BindInt(1, owner);
    advance.BindInt(2, cursor);
    advance.StepDone();
    Statement progress(
        db_.get(),
        "UPDATE notification_email_delivery AS old SET "
        "status='cancelled',last_error='newer_run_progress' "
        "WHERE user_id=?1 AND revision=?2 AND status='pending' AND "
        "json_extract(payload,'$.type')='training.progress' AND "
        "EXISTS(SELECT 1 FROM notification_email_delivery AS newer "
        "WHERE newer.user_id=old.user_id AND newer.revision=old.revision "
        "AND newer.created_at>old.created_at AND newer.status "
        "IN('pending','sending','delivered') AND "
        "json_extract(newer.payload,'$.run')=json_extract(old.payload,'$.run') "
        "AND json_extract(newer.payload,'$.type') "
        "IN('training.progress','training.completed'))");
    progress.BindInt(1, owner);
    progress.BindInt(2, settings.value("revision", 0));
    progress.StepDone();
  }
  Execute(db_.get(), "DELETE FROM notification_email_delivery WHERE status "
                     "IN('delivered','cancelled') AND created_at < " +
                         std::to_string(Now() - 30 * 86400));
  tx.Commit();
}
void EmailService::Bootstrap() {
  const auto file = CredentialsFile();
  if (file.empty() || !std::filesystem::is_regular_file(file))
    return;
  if ((std::filesystem::status(file).permissions() &
       (std::filesystem::perms::group_all |
        std::filesystem::perms::others_all)) != std::filesystem::perms::none)
    return;
  std::ifstream input(file);
  const auto config = Json::parse(input);
  const auto profiles = config.value("initial_profiles", Json::object());
  if (!profiles.contains("naim"))
    return;
  const auto profile = profiles.at("naim");
  Statement user(
      db_.get(),
      "SELECT id FROM users WHERE username=?1 AND role IN('admin','user','training_operator')");
  user.BindText(1, profile.at("username").get<std::string>());
  if (!user.StepRow())
    return;
  const auto owner = sqlite3_column_int(user.raw(), 0);
  if (Settings(owner).value("configured", false))
    return;
  Configure(owner, {{"email", profile.at("email")}, {"enabled", true}});
  if (profile.value("test", false))
    Test(owner);
}
void EmailService::Pump(const Sender &send) {
  Bootstrap();
  Collect();
  // The sender is shared. A stream of new events must not bypass an active
  // transport retry delay and keep a throttled SMTP account blocked.
  {
    // The sender retry state is independent from replaceable message history.
    Statement cooldown(db_.get(), "SELECT 1 FROM notification_email_transport "
                                  "WHERE id=1 AND retry_at>?1");
    cooldown.BindInt64(1, Now());
    if (cooldown.StepRow())
      return;
  }
  struct Item {
    std::string id, recipient, payload;
    int owner, revision, attempts;
  };
  std::vector<Item> items;
  {
    Statement q(
        db_.get(),
        "SELECT d.id,d.recipient,d.payload,d.user_id,d.revision,d.attempts "
        "FROM notification_email_delivery d WHERE d.status "
        "IN('pending','sending') AND d.next_attempt<=?1 ORDER BY "
        "CASE WHEN json_extract(d.payload,'$.severity')='critical' THEN 0 "
        "WHEN json_extract(d.payload,'$.run') IS NOT NULL THEN "
        "CASE WHEN json_extract(d.payload,'$.type')='training.progress' "
        "THEN 2 ELSE 1 END ELSE 3 END,"
        "created_at,id "
        "LIMIT 1");
    q.BindInt64(1, Now());
    while (q.StepRow())
      items.push_back({Text(q.raw(), 0), Text(q.raw(), 1), Text(q.raw(), 2),
                       sqlite3_column_int(q.raw(), 3),
                       sqlite3_column_int(q.raw(), 4),
                       sqlite3_column_int(q.raw(), 5)});
  }
  for (const auto &item : items) {
    const auto settings = Settings(item.owner);
    bool allowed = false;
    {
      Statement user(
          db_.get(),
          "SELECT 1 FROM users WHERE id=?1 AND role IN('admin','user','training_operator')");
      user.BindInt(1, item.owner);
      allowed = user.StepRow();
    }
    if (!allowed || settings.value("revision", 0) != item.revision ||
        (!settings.value("enabled", false) &&
         !item.id.starts_with("naim-test-"))) {
      Statement cancel(db_.get(), "UPDATE notification_email_delivery SET "
                                  "status='cancelled' WHERE id=?1");
      cancel.BindText(1, item.id);
      cancel.StepDone();
      continue;
    }
    const auto queued_event = Json::parse(item.payload);
    if (queued_event.contains("recovery_of")) {
      Statement prior(db_.get(),
                      "SELECT status FROM notification_email_delivery WHERE "
                      "id=?1 AND user_id=?2");
      prior.BindText(1, queued_event.at("recovery_of").get<std::string>());
      prior.BindInt(2, item.owner);
      const auto prior_status =
          prior.StepRow() ? Text(prior.raw(), 0) : "cancelled";
      if (prior_status != "delivered") {
        Statement defer(
            db_.get(),
            "UPDATE notification_email_delivery SET status=?2,next_attempt=?3 "
            "WHERE id=?1 AND status='pending'");
        defer.BindText(1, item.id);
        defer.BindText(2, prior_status == "pending" || prior_status == "sending"
                              ? "pending"
                              : "cancelled");
        defer.BindInt64(3, Now() + 10);
        defer.StepDone();
        continue;
      }
    }
    {
      Statement claim(db_.get(),
                      "UPDATE notification_email_delivery SET "
                      "status='sending',next_attempt=?2 WHERE id=?1 AND status "
                      "IN('pending','sending') AND next_attempt<=?3");
      claim.BindText(1, item.id);
      claim.BindInt64(2, Now() + 60);
      claim.BindInt64(3, Now());
      claim.StepDone();
      if (sqlite3_changes(db_.get()) != 1)
        continue;
    }
    std::string status = "delivered", error;
    int attempts = item.attempts + 1;
    try {
      const auto event = Json::parse(item.payload);
      if (send)
        send(item.recipient, item.id, event);
      else
        service_notifications::Send(
            CredentialsFile(), item.recipient, item.id,
            service_notifications::Render("NAIM", event));
    } catch (const service_notifications::DeliveryError &e) {
      error = e.what();
      status = e.permanent || attempts >= 12 ? "needs_attention" : "pending";
    } catch (const std::exception &) {
      error = "email_transport_unavailable";
      status = attempts >= 12 ? "needs_attention" : "pending";
    }
    const auto finished = Now();
    Transaction finish(db_.get());
    Statement done(db_.get(),
                   "UPDATE notification_email_delivery SET "
                   "status=?2,attempts=?3,last_error=?4,next_"
                   "attempt=?5,payload=CASE WHEN ?2='delivered' THEN "
                   "json_set(payload,'$.delivered_at',?6) ELSE payload END "
                   "WHERE id=?1 AND status='sending'");
    done.BindText(1, item.id);
    done.BindText(2, status);
    done.BindInt(3, attempts);
    done.BindText(4, error);
    done.BindInt64(5, finished + std::min<std::int64_t>(
                                     3600, 5LL << std::min(attempts, 9)));
    done.BindInt64(6, finished);
    done.StepDone();
    if (error == "email_delivery_unavailable" ||
        error == "email_transport_unavailable") {
      Statement defer(db_.get(), "UPDATE notification_email_transport SET "
                                 "retry_step=MIN(retry_step+1,9),"
                                 "retry_at=MAX(retry_at,?1+MIN(3600,5 << "
                                 "MIN(retry_step+1,9))) WHERE id=1");
      defer.BindInt64(1, finished);
      defer.StepDone();
    } else if (status == "delivered") {
      Statement healthy(
          db_.get(),
          "UPDATE notification_email_transport SET retry_at=0,retry_step=0 "
          "WHERE id=1 AND retry_at<=?1");
      healthy.BindInt64(1, finished);
      healthy.StepDone();
    }
    finish.Commit();
  }
}
} // namespace naim::controller

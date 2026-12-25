#include <set>
#include "naim/control/training/training_budget.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <utility>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;
using naim::sqlite_store_support::Exec;
using naim::sqlite_store_support::ToColumnText;
constexpr std::int64_t Hour = 3600000;
constexpr std::int64_t Maximum = 1000000LL * Hour;

std::int64_t Now() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
std::string NewId() {
  return naim::ComputeSha256Hex(naim::RandomTokenBase64(32)).substr(0, 32);
}
std::int64_t Milliseconds(double hours) {
  if (!std::isfinite(hours) || hours < 0 || hours > 1000000)
    throw std::invalid_argument(
        "Use a GPU-hour limit from zero through 1000000.");
  return static_cast<std::int64_t>(std::ceil(hours * Hour));
}
void TextValue(const std::string &value, std::size_t maximum = 200) {
  if (value.empty() || value.size() > maximum ||
      std::any_of(value.begin(), value.end(),
                  [](unsigned char c) { return c < 32 || c == 127; }))
    throw std::invalid_argument("Use a nonempty Training identifier or name "
                                "without control characters.");
}
class Transaction {
public:
  explicit Transaction(sqlite3 *db) : db_(db) { Exec(db_, "BEGIN IMMEDIATE"); }
  ~Transaction() {
    if (!done_)
      sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
  }
  void Commit() {
    Exec(db_, "COMMIT");
    done_ = true;
  }

private:
  sqlite3 *db_;
  bool done_ = false;
};
void BoundAssignment(const Json &lease, int assignment) {
  if (assignment <= 0 || lease.at("assignment_id") != assignment)
    throw TrainingBudgetConflict(
        "This GPU lease belongs to another worker assignment.");
}
} // namespace

TrainingBudgetLedger::TrainingBudgetLedger(const std::string &path, Clock clock)
    : clock_(clock ? std::move(clock) : Clock(Now)) {
  sqlite3 *raw = nullptr;
  if (sqlite3_open_v2(path.c_str(), &raw,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                          SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    if (raw)
      sqlite3_close(raw);
    throw std::runtime_error("Training budget storage is unavailable.");
  }
  db_.reset(raw);
  if (sqlite3_busy_timeout(raw, 5000) != SQLITE_OK)
    throw std::runtime_error(
        "Cannot configure the training budget storage wait.");
  EnsureMcpSchema(raw);
  Exec(
      raw,
      "CREATE TABLE IF NOT EXISTS training_budgets("
      "id TEXT PRIMARY KEY,name TEXT NOT NULL,owner_user_id INTEGER NOT NULL,"
      "creator_user_id INTEGER NOT NULL,limit_gpu_ms INTEGER NOT NULL "
      "CHECK(limit_gpu_ms>=0),"
      "created_at_ms INTEGER NOT NULL,updated_at_ms INTEGER NOT NULL);"
      "CREATE TABLE IF NOT EXISTS training_gpu_leases("
      "id TEXT PRIMARY KEY,budget_id TEXT NOT NULL,request_key TEXT NOT NULL "
      "UNIQUE,"
      "run_id TEXT NOT NULL,job_id TEXT NOT NULL,node_name TEXT NOT NULL,"
      "gpu_count INTEGER NOT NULL CHECK(gpu_count>0),maximum_gpu_ms INTEGER "
      "NOT NULL CHECK(maximum_gpu_ms>0),"
      "observed_gpu_ms INTEGER NOT NULL DEFAULT 0 CHECK(observed_gpu_ms>=0),"
      "charged_gpu_ms INTEGER NOT NULL DEFAULT 0 CHECK(charged_gpu_ms>=0),"
      "state TEXT NOT NULL CHECK(state IN "
      "('queued','active','settled','cancelled','expired')),"
      "assignment_id INTEGER NOT NULL DEFAULT 0,issued_at_ms INTEGER NOT NULL,"
      "start_before_ms INTEGER NOT NULL,deadline_ms INTEGER NOT NULL DEFAULT 0,"
      "receipt_id TEXT NOT NULL DEFAULT '',updated_at_ms INTEGER NOT NULL);"
      "CREATE INDEX IF NOT EXISTS training_gpu_leases_budget ON "
      "training_gpu_leases(budget_id,state);"
      "CREATE TABLE IF NOT EXISTS training_budget_changes("
      "id INTEGER PRIMARY KEY AUTOINCREMENT,budget_id TEXT NOT NULL,"
      "actor_user_id INTEGER NOT NULL,event TEXT NOT NULL,"
      "previous_gpu_ms INTEGER NOT NULL,limit_gpu_ms INTEGER NOT NULL,"
      "at_ms INTEGER NOT NULL);"
      "CREATE INDEX IF NOT EXISTS training_budget_changes_budget ON "
      "training_budget_changes(budget_id,id);");
}

Json TrainingBudgetLedger::Create(const std::string &name, double hours,
                                  int owner, int creator) {
  return CreateForRun(name, hours, owner, creator, {});
}

Json TrainingBudgetLedger::CreateForRun(const std::string &name, double hours,
                                        int owner, int creator,
                                        const std::string &run) {
  TextValue(name);
  const auto limit = Milliseconds(hours);
  if (owner < 0 || creator < 0)
    throw std::invalid_argument("Use a valid budget owner.");
  if (!run.empty())
    TextValue(run);
  const auto id =
      run.empty()
          ? NewId()
          : naim::ComputeSha256Hex("training-budget/run/" + run).substr(0, 32);
  const auto now = clock_();
  Transaction transaction(db_.get());
  Statement q(
      db_.get(),
      "INSERT OR IGNORE INTO training_budgets VALUES(?1,?2,?3,?4,?5,?6,?6)");
  q.BindText(1, id);
  q.BindText(2, name);
  q.BindInt(3, owner);
  q.BindInt(4, creator);
  q.BindInt64(5, limit);
  q.BindInt64(6, now);
  q.StepDone();
  const bool inserted = sqlite3_changes(db_.get()) != 0;
  const auto result = Read(id);
  if (result.at("name") != name || result.at("owner_user_id") != owner ||
      result.at("creator_user_id") != creator ||
      result.at("limit_gpu_ms") != limit)
    throw TrainingBudgetConflict(
        "This run already has a different experiment budget.");
  if (inserted) {
    Statement event(
        db_.get(),
        "INSERT INTO training_budget_changes"
        "(budget_id,actor_user_id,event,previous_gpu_ms,limit_gpu_ms,at_ms) "
        "VALUES(?1,?2,'created',0,?3,?4)");
    event.BindText(1, id);
    event.BindInt(2, creator);
    event.BindInt64(3, limit);
    event.BindInt64(4, now);
    event.StepDone();
  }
  transaction.Commit();
  return result;
}

Json TrainingBudgetLedger::RunUsage(const std::string &run, double hours) {
  const auto limit = Milliseconds(hours);
  Statement q(
      db_.get(),
      "SELECT COALESCE(SUM(CASE WHEN state='settled' THEN charged_gpu_ms "
      "WHEN state='active' THEN observed_gpu_ms ELSE 0 END),0),"
      "COALESCE(SUM(CASE WHEN state='queued' THEN maximum_gpu_ms "
      "WHEN state='active' THEN MAX(0,maximum_gpu_ms-observed_gpu_ms) ELSE 0 "
      "END),0) "
      "FROM training_gpu_leases WHERE run_id=?1");
  q.BindText(1, run);
  if (!q.StepRow())
    throw std::runtime_error("Cannot read the run GPU allocation ledger.");
  const auto used = sqlite3_column_int64(q.raw(), 0);
  const auto reserved = sqlite3_column_int64(q.raw(), 1);
  return {
      {"limit_gpu_ms", limit},
      {"used_gpu_ms", used},
      {"reserved_gpu_ms", reserved},
      {"remaining_gpu_ms", std::max<std::int64_t>(0, limit - used - reserved)},
      {"limit_hours", hours},
      {"used_hours", double(used) / Hour},
      {"reserved_hours", double(reserved) / Hour},
      {"remaining_hours",
       double(std::max<std::int64_t>(0, limit - used - reserved)) / Hour},
      {"limit_exceeded", used + reserved > limit}};
}

Json TrainingBudgetLedger::List(int user, bool admin) {
  Statement q(db_.get(),
              "SELECT id FROM training_budgets WHERE ?1 OR owner_user_id=?2 OR "
              "creator_user_id=?2 ORDER BY created_at_ms DESC,id");
  q.BindInt(1, admin);
  q.BindInt(2, user);
  Json values = Json::array();
  while (q.StepRow())
    values.push_back(Read(ToColumnText(q.raw(), 0)));
  return values;
}

std::int64_t TrainingBudgetLedger::AvailableForRun(
    const std::string &budget, const std::string &run, double limit_hours) {
  return std::min(Read(budget).at("remaining_gpu_ms").get<std::int64_t>(),
                  RunUsage(run, limit_hours)
                      .at("remaining_gpu_ms").get<std::int64_t>());
}

Json TrainingBudgetLedger::Read(const std::string &id) {
  Statement q(db_.get(),
              "SELECT "
              "b.id,b.name,b.owner_user_id,b.creator_user_id,b.limit_gpu_ms,b."
              "created_at_ms,b.updated_at_ms,"
              "COALESCE(SUM(CASE WHEN l.state='settled' THEN l.charged_gpu_ms "
              "WHEN l.state='active' THEN l.observed_gpu_ms ELSE 0 END),0),"
              "COALESCE(SUM(CASE WHEN l.state='queued' THEN l.maximum_gpu_ms "
              "WHEN l.state='active' THEN "
              "MAX(0,l.maximum_gpu_ms-l.observed_gpu_ms) ELSE 0 END),0),"
              "COALESCE(SUM(CASE WHEN l.state='active' AND l.deadline_ms<=?2 "
              "THEN 1 ELSE 0 END),0) "
              "FROM training_budgets b LEFT JOIN training_gpu_leases l ON "
              "l.budget_id=b.id WHERE b.id=?1 GROUP BY b.id");
  q.BindText(1, id);
  q.BindInt64(2, clock_());
  if (!q.StepRow())
    throw std::out_of_range("Training budget not found.");
  const auto number = [&](int column) {
    return static_cast<std::int64_t>(sqlite3_column_int64(q.raw(), column));
  };
  const auto limit = number(4), used = number(7), reserved = number(8);
  return {
      {"id", ToColumnText(q.raw(), 0)},
      {"name", ToColumnText(q.raw(), 1)},
      {"owner_user_id", number(2)},
      {"creator_user_id", number(3)},
      {"limit_gpu_ms", limit},
      {"used_gpu_ms", used},
      {"reserved_gpu_ms", reserved},
      {"remaining_gpu_ms", std::max<std::int64_t>(0, limit - used - reserved)},
      {"limit_hours", double(limit) / Hour},
      {"used_hours", double(used) / Hour},
      {"reserved_hours", double(reserved) / Hour},
      {"remaining_hours",
       double(std::max<std::int64_t>(0, limit - used - reserved)) / Hour},
      {"limit_exceeded", used + reserved > limit},
      {"confirmation_pending_count", number(9)},
      {"created_at_ms", number(5)},
      {"updated_at_ms", number(6)}};
}

Json TrainingBudgetLedger::Increase(const std::string &id, double hours,
                                    int actor) {
  if (actor < 0)
    throw std::invalid_argument("Use a valid budget change author.");
  const auto limit = Milliseconds(hours);
  Transaction transaction(db_.get());
  const auto previous = Read(id);
  if (limit < previous.at("limit_gpu_ms").get<std::int64_t>())
    throw TrainingBudgetConflict(
        "The shared budget limit cannot be reduced below its recorded limit.");
  Statement q(db_.get(), "UPDATE training_budgets SET "
                         "limit_gpu_ms=?2,updated_at_ms=?3 WHERE id=?1");
  q.BindText(1, id);
  q.BindInt64(2, limit);
  q.BindInt64(3, clock_());
  q.StepDone();
  if (limit != previous.at("limit_gpu_ms")) {
    Statement event(
        db_.get(),
        "INSERT INTO training_budget_changes"
        "(budget_id,actor_user_id,event,previous_gpu_ms,limit_gpu_ms,at_ms) "
        "VALUES(?1,?2,'increased',?3,?4,?5)");
    event.BindText(1, id);
    event.BindInt(2, actor);
    event.BindInt64(3, previous.at("limit_gpu_ms"));
    event.BindInt64(4, limit);
    event.BindInt64(5, clock_());
    event.StepDone();
  }
  const auto result = Read(id);
  transaction.Commit();
  return result;
}

Json TrainingBudgetLedger::History(const std::string &id) {
  Read(id);
  Statement q(
      db_.get(),
      "SELECT id,actor_user_id,event,previous_gpu_ms,limit_gpu_ms,at_ms "
      "FROM training_budget_changes WHERE budget_id=?1 ORDER BY id DESC LIMIT "
      "1000");
  q.BindText(1, id);
  Json items = Json::array();
  while (q.StepRow()) {
    const auto number = [&](int column) {
      return sqlite3_column_int64(q.raw(), column);
    };
    items.push_back({{"id", number(0)},
                     {"actor_user_id", number(1)},
                     {"event", ToColumnText(q.raw(), 2)},
                     {"previous_gpu_ms", number(3)},
                     {"limit_gpu_ms", number(4)},
                     {"previous_hours", double(number(3)) / Hour},
                     {"limit_hours", double(number(4)) / Hour},
                     {"at_ms", number(5)}});
  }
  return items;
}

Json TrainingBudgetLedger::Reserve(const std::string &budget,
                                   const std::string &key,
                                   const std::string &run,
                                   const std::string &job,
                                   const std::string &node, int count,
                                   std::int64_t maximum) {
  Transaction transaction(db_.get());
  const auto result = ReserveInsideTransaction(budget, key, run, job, node, count, maximum);
  transaction.Commit();
  return result;
}

Json TrainingBudgetLedger::ReserveGroup(
    const std::string &budget, const std::string &key,
    const std::string &run, const std::string &job,
    const std::vector<std::pair<std::string, int>> &members,
    std::int64_t gpu_ms_per_device) {
  if (members.empty() || gpu_ms_per_device < 10000 || gpu_ms_per_device > Maximum)
    throw std::invalid_argument("Set a bounded allowance for every training device.");
  Transaction transaction(db_.get());
  std::set<std::string> seen;
  Json leases = Json::array();
  for (std::size_t index = 0; index < members.size(); ++index) {
    const auto &[node, count] = members[index];
    if (count < 1 || count > 1024 || gpu_ms_per_device > Maximum / count ||
        !seen.insert(node).second)
      throw std::invalid_argument("Reserve each training worker once with valid GPU time.");
    const auto lease_key = index == 0 ? key : key + "/member/" + std::to_string(index);
    leases.push_back(ReserveInsideTransaction(
        budget, lease_key, run, job, node, count, count * gpu_ms_per_device));
  }
  transaction.Commit();
  return leases;
}

Json TrainingBudgetLedger::ReserveLoraPair(
    const std::string &budget, const std::string &key,
    const std::string &run, const std::string &job, const std::string &primary,
    const std::string &peer, std::int64_t gpu_ms_per_node) {
  if (primary == peer)
    throw std::invalid_argument("Reserve two distinct LoRA workers.");
  Transaction transaction(db_.get());
  const auto first = ReserveInsideTransaction(budget, key, run, job, primary,
                                              1, gpu_ms_per_node);
  const auto second = ReserveInsideTransaction(budget, key + "/peer", run, job,
                                               peer, 1, gpu_ms_per_node);
  transaction.Commit();
  return Json::array({first, second});
}

Json TrainingBudgetLedger::ReserveInsideTransaction(
    const std::string &budget, const std::string &key,
    const std::string &run, const std::string &job, const std::string &node,
    int count, std::int64_t maximum) {
  for (const auto &text : {budget, key, run, job, node})
    TextValue(text);
  if (count <= 0 || count > 1024 || maximum < count * 10000LL ||
      maximum > Maximum)
    throw std::invalid_argument(
        "Reserve at least ten seconds for each selected GPU.");
  Statement existing(db_.get(),
                     "SELECT id FROM training_gpu_leases WHERE request_key=?1");
  existing.BindText(1, key);
  if (existing.StepRow()) {
    const auto previous = Lease(ToColumnText(existing.raw(), 0));
    if (previous.at("budget_id") != budget || previous.at("run_id") != run ||
        previous.at("job_id") != job || previous.at("node_name") != node ||
        previous.at("gpu_count") != count ||
        previous.at("maximum_gpu_ms") != maximum)
      throw TrainingBudgetConflict(
          "The GPU reservation key already identifies different work.");
    return previous;
  }
  CheckMcpGpuReservation(db_.get(), run, maximum);
  if (Read(budget).at("remaining_gpu_ms").get<std::int64_t>() < maximum)
    throw TrainingBudgetConflict(
        "The shared experiment GPU budget has insufficient unreserved time.");
  const auto id = NewId();
  const auto now = clock_();
  Statement q(
      db_.get(),
      "INSERT INTO "
      "training_gpu_leases(id,budget_id,request_key,run_id,job_id,node_name,"
      "gpu_count,maximum_gpu_ms,state,issued_at_ms,start_before_ms,updated_at_"
      "ms) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,'queued',?9,?10,?9)");
  q.BindText(1, id);
  q.BindText(2, budget);
  q.BindText(3, key);
  q.BindText(4, run);
  q.BindText(5, job);
  q.BindText(6, node);
  q.BindInt(7, count);
  q.BindInt64(8, maximum);
  q.BindInt64(9, now);
  q.BindInt64(10, now + 600000);
  q.StepDone();
  return Lease(id);
}

Json TrainingBudgetLedger::Lease(const std::string &id) {
  Statement q(db_.get(),
              "SELECT "
              "id,budget_id,request_key,run_id,job_id,node_name,gpu_count,"
              "maximum_gpu_ms,observed_gpu_ms,charged_gpu_ms,state,assignment_"
              "id,issued_at_ms,start_before_ms,deadline_ms,receipt_id,updated_"
              "at_ms FROM training_gpu_leases WHERE id=?1");
  q.BindText(1, id);
  if (!q.StepRow())
    throw std::out_of_range("Training GPU lease not found.");
  Json value;
  const char *names[] = {"id",
                         "budget_id",
                         "request_key",
                         "run_id",
                         "job_id",
                         "node_name",
                         "gpu_count",
                         "maximum_gpu_ms",
                         "observed_gpu_ms",
                         "charged_gpu_ms",
                         "state",
                         "assignment_id",
                         "issued_at_ms",
                         "start_before_ms",
                         "deadline_ms",
                         "receipt_id",
                         "updated_at_ms"};
  for (int i = 0; i < 17; ++i) {
    if (i <= 5 || i == 10 || i == 15)
      value[names[i]] = ToColumnText(q.raw(), i);
    else
      value[names[i]] =
          static_cast<std::int64_t>(sqlite3_column_int64(q.raw(), i));
  }
  value["confirmation_required"] =
      value.at("state") == "active" &&
      value.at("deadline_ms").get<std::int64_t>() <= clock_();
  value["server_now_ms"] = clock_();
  return value;
}

std::optional<Json>
TrainingBudgetLedger::FindReservation(const std::string &key) {
  Statement q(db_.get(),
              "SELECT id FROM training_gpu_leases WHERE request_key=?1");
  q.BindText(1, key);
  if (!q.StepRow())
    return std::nullopt;
  return Lease(ToColumnText(q.raw(), 0));
}

Json TrainingBudgetLedger::Leases(const std::string &budget) {
  Read(budget);
  Statement q(db_.get(), "SELECT id FROM training_gpu_leases WHERE "
                         "budget_id=?1 ORDER BY issued_at_ms,id");
  q.BindText(1, budget);
  Json values = Json::array();
  while (q.StepRow())
    values.push_back(Lease(ToColumnText(q.raw(), 0)));
  return values;
}

Json TrainingBudgetLedger::Activate(const std::string &id, int assignment,
                                    const std::string &node) {
  if (assignment <= 0)
    throw std::invalid_argument(
        "Claim the worker assignment before GPU allocation.");
  Transaction transaction(db_.get());
  const auto value = Lease(id);
  CheckMcpGpuReservation(db_.get(), value.at("run_id"), 0);
  const auto now = clock_();
  if (value.at("node_name") != node)
    throw TrainingBudgetConflict("The GPU lease belongs to another node.");
  if (value.at("assignment_id") != 0)
    BoundAssignment(value, assignment);
  if (value.at("state") == "active") {
    BoundAssignment(value, assignment);
    if (value.at("deadline_ms").get<std::int64_t>() <= now)
      throw TrainingBudgetConflict("The GPU allocation window has ended.");
    transaction.Commit();
    return value;
  }
  if (value.at("state") != "queued" ||
      value.at("start_before_ms").get<std::int64_t>() <= now)
    throw TrainingBudgetConflict(
        "This GPU lease cannot start. Request a new attempt.");
  const auto duration = value.at("maximum_gpu_ms").get<std::int64_t>() /
                        value.at("gpu_count").get<int>();
  Statement q(db_.get(), "UPDATE training_gpu_leases SET "
                         "state='active',assignment_id=?2,deadline_ms=?3,"
                         "updated_at_ms=?4 WHERE id=?1");
  q.BindText(1, id);
  q.BindInt(2, assignment);
  q.BindInt64(3, now + duration);
  q.BindInt64(4, now);
  q.StepDone();
  const auto result = Lease(id);
  transaction.Commit();
  return result;
}

void TrainingBudgetLedger::RenewQueued(const std::string &id, int assignment,
                                       const std::string &node,
                                       const std::string &job) {
  if (assignment <= 0)
    throw std::invalid_argument(
        "Claim the assignment before input preparation.");
  Transaction transaction(db_.get());
  const auto value = Lease(id);
  if (value.at("node_name") != node || value.at("job_id") != job)
    throw TrainingBudgetConflict(
        "The queued GPU lease belongs to different work.");
  if (value.at("assignment_id") != 0)
    BoundAssignment(value, assignment);
  if (value.at("state") == "queued") {
    const auto now = clock_();
    if (value.at("start_before_ms").get<std::int64_t>() <= now)
      throw TrainingBudgetConflict(
          "The unactivated GPU reservation expired. Start a new attempt.");
    Statement q(db_.get(), "UPDATE training_gpu_leases SET assignment_id=?2,"
                           "start_before_ms=?3,updated_at_ms=?4 WHERE id=?1");
    q.BindText(1, id);
    q.BindInt(2, assignment);
    q.BindInt64(3, now + 600000);
    q.BindInt64(4, now);
    q.StepDone();
  }
  transaction.Commit();
}

Json TrainingBudgetLedger::Observe(const std::string &id, int assignment,
                                   std::int64_t used) {
  if (used < 0 || used > Maximum)
    throw std::invalid_argument("Use a nonnegative GPU allocation duration.");
  Transaction transaction(db_.get());
  const auto value = Lease(id);
  BoundAssignment(value, assignment);
  if (value.at("state") != "active")
    throw TrainingBudgetConflict("This GPU lease is not active.");
  Statement q(
      db_.get(),
      "UPDATE training_gpu_leases SET "
      "observed_gpu_ms=MAX(observed_gpu_ms,?2),updated_at_ms=?3 WHERE id=?1");
  q.BindText(1, id);
  q.BindInt64(2, used);
  q.BindInt64(3, clock_());
  q.StepDone();
  const auto result = Lease(id);
  transaction.Commit();
  return result;
}

Json TrainingBudgetLedger::Settle(const std::string &id, int assignment,
                                  std::int64_t actual,
                                  const std::string &receipt) {
  TextValue(receipt);
  if (actual < 0 || actual > Maximum)
    throw std::invalid_argument("Use a valid final GPU allocation duration.");
  Transaction transaction(db_.get());
  const auto value = Lease(id);
  BoundAssignment(value, assignment);
  if (value.at("state") == "settled") {
    if (value.at("charged_gpu_ms") != actual ||
        value.at("receipt_id") != receipt)
      throw TrainingBudgetConflict(
          "The final GPU receipt differs from the recorded receipt.");
    transaction.Commit();
    return value;
  }
  if (value.at("state") != "active" ||
      actual < value.at("observed_gpu_ms").get<std::int64_t>())
    throw TrainingBudgetConflict(
        "The final GPU receipt cannot reduce confirmed allocation time.");
  Statement q(db_.get(), "UPDATE training_gpu_leases SET "
                         "state='settled',charged_gpu_ms=?2,receipt_id=?3,"
                         "updated_at_ms=?4 WHERE id=?1");
  q.BindText(1, id);
  q.BindInt64(2, actual);
  q.BindText(3, receipt);
  q.BindInt64(4, clock_());
  q.StepDone();
  const auto result = Lease(id);
  transaction.Commit();
  return result;
}

Json TrainingBudgetLedger::ReleaseUnstarted(const std::string &id,
                                            int assignment,
                                            const std::string &node,
                                            const std::string &receipt) {
  TextValue(receipt);
  if (assignment <= 0)
    throw std::invalid_argument(
        "Identify the worker assignment in its receipt.");
  Transaction transaction(db_.get());
  const auto value = Lease(id);
  if (value.at("node_name") != node)
    throw TrainingBudgetConflict("The GPU lease belongs to another node.");
  if (value.at("assignment_id") != 0)
    BoundAssignment(value, assignment);
  if (value.at("state") == "settled") {
    if (value.at("charged_gpu_ms") != 0 || value.at("receipt_id") != receipt)
      throw TrainingBudgetConflict("The unstarted GPU receipt changed.");
    transaction.Commit();
    return value;
  }
  if (value.at("observed_gpu_ms") != 0)
    throw TrainingBudgetConflict(
        "An unstarted receipt cannot remove confirmed GPU use.");
  Statement q(db_.get(), "UPDATE training_gpu_leases SET "
                         "state='settled',assignment_id=?2,charged_gpu_ms=0,"
                         "receipt_id=?3,updated_at_ms=?4 WHERE id=?1");
  q.BindText(1, id);
  q.BindInt(2, assignment);
  q.BindText(3, receipt);
  q.BindInt64(4, clock_());
  q.StepDone();
  const auto result = Lease(id);
  transaction.Commit();
  return result;
}

void TrainingBudgetLedger::CancelQueued(const std::string &id) {
  Transaction transaction(db_.get());
  const auto value = Lease(id);
  if (value.at("state") == "active")
    throw TrainingBudgetConflict(
        "Confirm GPU release before returning an active reservation.");
  if (value.at("state") == "queued") {
    Statement q(db_.get(), "UPDATE training_gpu_leases SET "
                           "state='cancelled',updated_at_ms=?2 WHERE id=?1");
    q.BindText(1, id);
    q.BindInt64(2, clock_());
    q.StepDone();
  }
  transaction.Commit();
}

void TrainingBudgetLedger::ExpireQueued() {
  Statement q(db_.get(),
              "UPDATE training_gpu_leases SET state='expired',updated_at_ms=?1 "
              "WHERE state='queued' AND start_before_ms<=?1");
  q.BindInt64(1, clock_());
  q.StepDone();
}

} // namespace naim::controller

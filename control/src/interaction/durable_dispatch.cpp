#include "naim/control/interaction/durable_dispatch.h"

#include <sqlite3.h>

#include <algorithm>
#include <iostream>
#include <nlohmann/json.hpp>
#include <vector>

#include "naim/control/interaction/active_device_dispatch.h"
#include "naim/control/interaction/interaction_dispatch_registry.h"
#include "naim/control/plane/plane_app_service.h"
#include "naim/http/controller_request_context.h"
#include "naim/http/scoped_interaction_client_cancellation.h"
#include "naim/runtime/scheduling_telemetry.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {
namespace {
using namespace std::chrono;
using Queue = InteractionDispatchQueue;
using Json = nlohmann::json;

int64_t Now() {
  return duration_cast<milliseconds>(system_clock::now().time_since_epoch())
      .count();
}

[[noreturn]] void Failed() {
  throw InteractionDispatchError("dispatch_storage_unavailable", 503);
}

class Statement {
 public:
  Statement(sqlite3* db, const char* sql) {
    if (sqlite3_prepare_v2(db, sql, -1, &stmt_, nullptr) != SQLITE_OK) Failed();
  }
  ~Statement() { sqlite3_finalize(stmt_); }
  Statement(const Statement&) = delete;
  Statement& Bind(int i, int64_t n) {
    if (sqlite3_bind_int64(stmt_, i, n) != SQLITE_OK) Failed();
    return *this;
  }
  Statement& Bind(int i, const std::string& s) {
    if (sqlite3_bind_text(stmt_, i, s.data(), static_cast<int>(s.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK)
      Failed();
    return *this;
  }
  bool Next() {
    int code = sqlite3_step(stmt_);
    if (code != SQLITE_DONE && code != SQLITE_ROW) Failed();
    return code == SQLITE_ROW;
  }
  int64_t Number(int i) const { return sqlite3_column_int64(stmt_, i); }
  std::string Text(int i) const {
    const auto* p = sqlite3_column_text(stmt_, i);
    return p ? reinterpret_cast<const char*>(p) : "";
  }

 private:
  sqlite3_stmt* stmt_ = nullptr;
};

class Journal {
 public:
  explicit Journal(const std::string& path) {
    sqlite3* db = nullptr;
    auto rc =
        sqlite3_open_v2(path.c_str(), &db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr);
    handle_.reset(db);
    if (rc != SQLITE_OK) Failed();
    sqlite3_busy_timeout(db, 3000);
  }
  sqlite3* get() const { return handle_.get(); }
  void Exec(const char* sql) {
    if (sqlite3_exec(get(), sql, nullptr, nullptr, nullptr) != SQLITE_OK)
      Failed();
  }
  void Init() {
    Exec(
        "CREATE TABLE IF NOT EXISTS dispatch_wait_v1("
        "id INTEGER PRIMARY KEY AUTOINCREMENT, lane TEXT NOT NULL, owner TEXT "
        "NOT NULL,"
        "digest TEXT NOT NULL, started INTEGER NOT NULL, expires INTEGER NOT "
        "NULL,"
        "state TEXT NOT NULL, work TEXT NOT NULL, result TEXT NOT NULL DEFAULT "
        "'')");
    Exec(
        "CREATE INDEX IF NOT EXISTS dispatch_owner_v1 ON "
        "dispatch_wait_v1(owner)");
    Exec(
        "CREATE INDEX IF NOT EXISTS dispatch_expiry_v1 ON "
        "dispatch_wait_v1(expires)");
  }
  void Purge() {
    Statement(get(), "DELETE FROM dispatch_wait_v1 WHERE expires<=?")
        .Bind(1, Now())
        .Next();
  }

 private:
  std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> handle_{
      nullptr, sqlite3_close_v2};
};

std::string Header(const HttpRequest& r, const std::string& name) {
  const auto it = r.headers.find(name);
  return it == r.headers.end() ? "" : it->second;
}

// Never store the HTTP headers, session token or model prompt.
std::string Owner(const HttpRequest& r, const std::string& lane,
                  const std::string& key) {
  return ComputeSha256Hex(
      Json::array({lane, r.path, Header(r, "authorization"),
                   Header(r, "x-naim-session-token"), Header(r, "cookie"), key})
          .dump());
}

std::atomic<bool> closing{false};
struct Ticket {
  int64_t id = 0;
  int64_t started = 0;
  int64_t expires = 0;
  std::string work;
  std::string result;
};

// One transaction assigns a wait record to one caller. A new process can
// reattach a waiting caller, never an operation already handed to a runtime.
Ticket Enqueue(Journal& db, const std::string& lane, const std::string& owner,
               const std::string& digest, int64_t expires,
               const std::string& work) {
  db.Exec("BEGIN IMMEDIATE");
  db.Purge();
  Ticket t;
  {
    Statement find(
        db.get(),
        "SELECT id,started,expires,work,result,state,digest FROM "
        "dispatch_wait_v1 "
        "WHERE owner=? AND (state='detached' OR ?<>'' ) ORDER BY id LIMIT 1");
    find.Bind(1, owner).Bind(2, work);
    if (find.Next()) {
      if (find.Text(6) != digest)
        throw InteractionDispatchError("dispatch_key_conflict", 409);
      const auto state = find.Text(5);
      if (state != "detached" && state != "complete")
        throw InteractionDispatchError(state == "running"
                                           ? "dispatch_outcome_pending"
                                           : "dispatch_in_progress",
                                       409);
      t = {find.Number(0), find.Number(1), find.Number(2), find.Text(3),
           find.Text(4)};
    }
  }
  if (t.id == 0) {
    t.started = Now();
    t.expires = expires;
    t.work = work;
    Statement(db.get(),
              "INSERT INTO "
              "dispatch_wait_v1(lane,owner,digest,started,expires,state,work)"
              " VALUES(?,?,?,?,?,'waiting',?)")
        .Bind(1, lane)
        .Bind(2, owner)
        .Bind(3, digest)
        .Bind(4, t.started)
        .Bind(5, expires)
        .Bind(6, work)
        .Next();
    t.id = sqlite3_last_insert_rowid(db.get());
  } else if (t.result.empty()) {
    Statement(db.get(),
              "UPDATE dispatch_wait_v1 SET state='waiting' WHERE id=?")
        .Bind(1, t.id)
        .Next();
  }
  db.Exec("COMMIT");
  return t;
}

void LogQueueEvent(const std::string& request_id, const std::string& lane,
                   InteractionRequestClass kind, const char* outcome,
                   const std::string& reason, std::int64_t wait_ms,
                   const Queue::DecisionMetrics& metrics) noexcept {
  if (!IsSchedulingRequestId(request_id)) return;
  try {
    constexpr std::string_view classes[] = {"interactive", "orchestrator", "background"};
    Json event{
        {"event", "queue"},
        {"request_id", request_id},
        {"plane", lane.substr(0, lane.find('/'))},
        {"lane", lane},
        {"request_class", classes[static_cast<std::size_t>(kind)]},
        {"outcome", outcome},
        {"reason", reason},
        {"queue_wait_ms", wait_ms},
        {"decision_ms", duration<double, std::milli>(metrics.decision_time).count()},
    };
    if (metrics.same_snapshot_eligible) {
      event["same_snapshot_eligible"] = *metrics.same_snapshot_eligible;
      event["baseline_eligible"] = *metrics.baseline_eligible;
      event["baseline_policy"] = "queue_without_cross_plane_fairness";
    }
    if (metrics.learned_background) event["aging_protected"] = true;
    if (kind == InteractionRequestClass::Background) {
      event["isolated_background"] = metrics.isolated_background;
      event["background_cost_class"] = metrics.background_cost_class;
      if (metrics.background_input_tokens_estimate > 0)
        event["background_input_tokens_estimate"] = metrics.background_input_tokens_estimate;
    }
    if (metrics.waited_for_long_background_quiet) event["waited_for_long_background_quiet"] = true;
    if (metrics.compact_background_quiet) event["compact_background_quiet"] = true;
    LogSchedulingEvent(event);
  } catch (...) {
    // Preserve the queue decision when an event cannot be written.
  }
}

std::shared_ptr<Queue::Permit> Admit(const std::shared_ptr<Queue>& queue,
                                     Journal& db, const Ticket& t,
                                     InteractionRequestClass kind,
                                     steady_clock::time_point deadline,
                                     Queue::BackgroundPolicy policy,
                                     const std::string& lane,
                                     const std::string& request_id,
                                     const Queue::AdmissionCheck& admission,
                                     std::stop_token stop = {}, bool no_wait = false) {
  const auto now = Now();
  auto until =
      std::min(deadline, steady_clock::now() + milliseconds(t.expires - now));
  Queue::DecisionMetrics metrics;
  try {
    auto permit = queue->Acquire(
        kind, until,
        [&] {
          if (closing || stop.stop_requested())
            throw InteractionDispatchError("dispatch_restarting", 503);
          if (t.work.empty()) ScopedInteractionClientCancellation::Check();
        },
        policy, milliseconds(std::max<int64_t>(0, now - t.started)),
        request_id.empty() ? nullptr : &metrics, admission, no_wait);
    if (!permit) throw InteractionDispatchError("dispatch_policy_changed", 409);
    Statement(db.get(), t.work.empty()
                            ? "DELETE FROM dispatch_wait_v1 WHERE id=? AND "
                              "state='waiting' AND expires>?"
                            : "UPDATE dispatch_wait_v1 SET "
                              "state='running',work='',expires=?2+600000 WHERE "
                              "id=?1 AND state='waiting' AND expires>?2")
        .Bind(1, t.id)
        .Bind(2, Now())
        .Next();
    if (sqlite3_changes(db.get()) != 1)
      throw InteractionDispatchError("dispatch_expired", 504);
    LogQueueEvent(request_id, lane, kind, "granted", "none", permit->wait_ms(), metrics);
    return permit;
  } catch (...) {
    try {
      throw;
    } catch (const InteractionDispatchError& error) {
      LogQueueEvent(request_id, lane, kind, "blocked", error.code,
                    std::max<std::int64_t>(0, Now() - t.started), metrics);
    } catch (...) {
      LogQueueEvent(request_id, lane, kind, "interrupted", "exception",
                    std::max<std::int64_t>(0, Now() - t.started), metrics);
    }
    if (!closing && !stop.stop_requested())
      Statement(db.get(),
                "DELETE FROM dispatch_wait_v1 WHERE id=? AND state='waiting'")
          .Bind(1, t.id)
          .Next();
    throw;
  }
}

HttpResponse Decode(const std::string& s) {
  auto j = Json::parse(s);
  HttpResponse r;
  r.status_code = j.at("status").get<int>();
  r.content_type = j.at("type").get<std::string>();
  r.body = j.at("body").get<std::string>();
  r.headers["x-naim-dispatch-replayed"] = "true";
  return r;
}

HttpResponse ExecuteImage(Journal& db, const Ticket& t, const std::string& path,
                          const ControllerNodeNames& nodes,
                          std::stop_token stop = {}) {
  if (!t.result.empty()) return Decode(t.result);
  const auto job = Json::parse(t.work);
  const auto plane = job.at("plane").get<std::string>();
  const auto app = job.at("app").get<std::string>();
  const int generation = job.at("generation").get<int>();
  const auto request_id = SchedulingRequestId(job.value("request_id", std::string{}));
  ControllerStore store(path);
  store.Initialize();
  const auto valid = [&] {
    const auto record = store.LoadPlane(plane);
    return record && record->state == "running" &&
           record->generation == generation && record->applied_generation == generation;
  };
  if (!valid()) throw InteractionDispatchError("dispatch_plane_changed", 409);
  const auto state = store.LoadDesiredState(plane);
  if (!state || !valid())
    throw InteractionDispatchError("dispatch_plane_changed", 409);
  auto queue = InteractionDispatchRegistry::Instance().ForImageApp(*state, app);
  if (!queue) throw InteractionDispatchError("dispatch_unavailable", 409);
  const auto lane = plane + "/apps/" + app;
  const auto admission = InteractionDispatchRegistry::ImageAdmission(*state, app, path, request_id);
  auto permit = Admit(queue, db, t, InteractionRequestClass::Background,
                      steady_clock::now() + seconds(90),
                      Queue::BackgroundPolicy::IdleOnly, lane, request_id, admission, stop);
  if (!valid()) throw InteractionDispatchError("dispatch_plane_changed", 409);
  ScopedInteractionClientDetach detached;
  ActiveDeviceDispatch active(path, plane, generation, "app:" + app, permit);
  active.Start();
  std::optional<RuntimeResult> sent;
  try {
    sent = PlaneAppService(nodes).Send(path, *state, app, "POST", "/v1/images/generations",
        job.at("body").get<std::string>(), {{"Content-Type", "application/json"},
         {std::string(kSchedulingRequestHeader), request_id}});
  } catch (const ControllerTransportError& error) {
    if (!error.MayHaveStarted()) active.Complete();
    throw;
  }
  if (!sent || sent->OutcomeKnown()) active.Complete();
  if (!sent) throw InteractionDispatchError("dispatch_app_unavailable", 503);
  auto r = sent->AsAnswer();
  if (r.body.size() <= 4 * 1024 * 1024 && Json::accept(r.body)) {
    const auto encoded = Json{
        {"status", r.status_code},
        {"type", r.content_type},
        {"body", r.body}}.dump();
    Statement(db.get(),
              "UPDATE dispatch_wait_v1 SET result=?,state='complete' WHERE "
              "id=? AND state='running'")
        .Bind(1, encoded)
        .Bind(2, t.id)
        .Next();
  }
  r.headers["x-naim-dispatch-queue-wait-ms"] =
      std::to_string(permit->wait_ms());
  return r;
}
}  // namespace

std::shared_ptr<Queue::Permit> AcquireDurable(
    const std::shared_ptr<Queue>& queue, const std::string& path,
    const std::string& lane, InteractionRequestClass kind,
    steady_clock::time_point deadline, Queue::BackgroundPolicy policy,
    const std::string& request_id, const Queue::AdmissionCheck& admission, bool no_wait) {
  if (!queue) return {};
  auto* request = ControllerRequestContext::Current();
  if (!request || path.empty() || path == ":memory:") {
    Queue::DecisionMetrics metrics;
    const auto started = steady_clock::now();
    try {
      auto permit = queue->Acquire(
          kind, deadline, [] { ScopedInteractionClientCancellation::Check(); },
          policy, {}, request_id.empty() ? nullptr : &metrics, admission, no_wait);
      if (permit) LogQueueEvent(request_id, lane, kind, "granted", "none", permit->wait_ms(), metrics);
      return permit;
    } catch (const InteractionDispatchError& error) {
      LogQueueEvent(request_id, lane, kind, "blocked", error.code,
                    duration_cast<milliseconds>(steady_clock::now() - started).count(), metrics);
      throw;
    } catch (...) {
      LogQueueEvent(request_id, lane, kind, "interrupted", "exception",
                    duration_cast<milliseconds>(steady_clock::now() - started).count(), metrics);
      throw;
    }
  }
  const auto digest = ComputeSha256Hex(request->body);
  const auto owner = Owner(*request, lane,
                           Header(*request, "idempotency-key") + ":" + digest +
                               ":" + std::to_string(int(kind)));
  Journal db(path);
  const auto expiry =
      Now() +
      duration_cast<milliseconds>(deadline - steady_clock::now()).count();
  auto t = Enqueue(db, lane, owner, digest, expiry, {});
  return Admit(queue, db, t, kind, deadline, policy, lane, request_id, admission, {}, no_wait);
}

std::optional<HttpResponse> RunDurableImage(const std::string& path,
                                            const ControllerNodeNames& nodes,
                                            const std::string& plane,
                                            int generation,
                                            const std::string& app,
                                            const std::string& body,
                                            const std::string& request_id) {
  auto* request = ControllerRequestContext::Current();
  if (!request || path.empty() || path == ":memory:") return {};
  const auto key = Header(*request, "idempotency-key");
  if (key.empty()) return {};
  if (key.size() > 160 || body.size() > 65536 || !Json::accept(body))
    throw InteractionDispatchError("invalid_dispatch_job", 400);
  const auto lane = plane + "/apps/" + app;
  Json work{
      {"plane", plane},
      {"generation", generation},
      {"app", app},
      {"body", body}};
  // Keep the content digest independent of the correlation ID so clients
  // can retry a durable operation without substituting its original ID.
  const auto digest = ComputeSha256Hex(work.dump());
  work["request_id"] = SchedulingRequestId(request_id);
  Journal db(path);
  auto t = Enqueue(db, lane, Owner(*request, lane, key), digest,
                   Now() + 90000, work.dump());
  return ExecuteImage(db, t, path, nodes);
}

std::jthread RecoverDispatch(const std::string& path, ControllerNodeNames nodes,
                             std::stop_token shutdown) {
  if (path.empty() || path == ":memory:") return {};
  closing = false;
  Journal db(path);
  db.Init();
  db.Exec("BEGIN IMMEDIATE");
  db.Purge();
  db.Exec("UPDATE dispatch_wait_v1 SET state='detached' WHERE state='waiting'");
  db.Exec("COMMIT");
  return std::jthread([path, nodes = std::move(nodes),
                       shutdown](std::stop_token stop) {
    std::stop_callback on_shutdown(shutdown, [] { closing = true; });
    try {
      Journal worker(path);
      std::vector<Ticket> pending;
      {
        Statement rows(worker.get(),
                       "SELECT id,started,expires,work FROM dispatch_wait_v1 "
                       "WHERE state='detached' AND work<>'' ORDER BY id");
        while (rows.Next())
          pending.push_back({rows.Number(0),
                             rows.Number(1),
                             rows.Number(2),
                             rows.Text(3),
                             {}});
      }
      for (const auto& t : pending) {
        if (stop.stop_requested() || closing) return;
        Statement(worker.get(),
                  "UPDATE dispatch_wait_v1 SET state='waiting' WHERE id=? AND "
                  "state='detached' AND expires>?")
            .Bind(1, t.id)
            .Bind(2, Now())
            .Next();
        if (sqlite3_changes(worker.get()) != 1) continue;
        try {
          ExecuteImage(worker, t, path, nodes, stop);
        } catch (const std::exception&) {
          std::cerr << "dispatch recovery deferred or expired id=" << t.id
                    << '\n';
        }
      }
      while (!stop.stop_requested() && !closing) {
        for (int i = 0; i < 60 && !stop.stop_requested() && !closing; ++i)
          std::this_thread::sleep_for(milliseconds(250));
        worker.Purge();
      }
    } catch (const std::exception&) {
      std::cerr << "dispatch journal maintenance failed\n";
    }
  });
}
}  // namespace naim::controller

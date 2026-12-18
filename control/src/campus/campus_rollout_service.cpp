#include "naim/control/campus/campus_rollout_service.h"

#include <algorithm>
#include <exception>
#include <random>
#include <stdexcept>
#include <string_view>

#include "naim/control/campus/campus_request_error.h"
#include "naim/state/sqlite_statement.h"
#include "naim/control/office/plane_office_service.h"

namespace naim::controller {

using nlohmann::json;

CampusRolloutService::CampusRolloutService(const std::string& db_path,
                                           const ICampusOfficeClient& offices)
    : db_(nullptr, sqlite3_close), offices_(offices) {
  sqlite3* raw = nullptr;
  if (sqlite3_open_v2(db_path.c_str(), &raw,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    if (raw) sqlite3_close(raw);
    throw std::runtime_error("campus rollout storage is not available");
  }
  db_.reset(raw);
  sqlite3_busy_timeout(raw, 10000);
  Execute(R"SQL(
CREATE TABLE IF NOT EXISTS campus_rollouts(
  id TEXT PRIMARY KEY, state TEXT NOT NULL, next_wave_at INTEGER NOT NULL,
  created_at INTEGER NOT NULL, document TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS campus_rollouts_due ON campus_rollouts(state, next_wave_at);
)SQL");
}

void CampusRolloutService::Execute(const std::string& sql) {
  if (sqlite3_exec(db_.get(), sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) {
    throw std::runtime_error(std::string("campus rollout storage: ") + sqlite3_errmsg(db_.get()));
  }
}

template <typename Work>
auto CampusRolloutService::InTransaction(Work&& work) {
  Execute("BEGIN IMMEDIATE");
  try {
    auto result = work();
    Execute("COMMIT");
    return result;
  } catch (...) {
    sqlite3_exec(db_.get(), "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
}

std::string CampusRolloutService::Text(sqlite3_stmt* statement, int column) {
  const auto* value = sqlite3_column_text(statement, column);
  return value == nullptr ? std::string() : reinterpret_cast<const char*>(value);
}

std::string CampusRolloutService::NewId() {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::random_device device;
  std::string id = "rollout-";
  for (int index = 0; index < 12; ++index) id.push_back(kHex[device() % kHex.size()]);
  return id;
}

int CampusRolloutService::Percent(const json& body, const char* key, int fallback, int minimum) {
  if (!body.contains(key)) return fallback;
  const auto& value = body.at(key);
  if (!value.is_number_integer() || value.get<int>() < minimum || value.get<int>() > 100) {
    throw CampusRequestError(400, "invalid_" + std::string(key),
                             std::string(key) + " must be an integer from " +
                                 std::to_string(minimum) + " to 100");
  }
  return value.get<int>();
}

std::size_t CampusRolloutService::WaveSize(std::size_t planes, int wave_percent) {
  const auto size = (planes * static_cast<std::size_t>(wave_percent) + 99) / 100;
  return std::clamp<std::size_t>(size, 1, std::max<std::size_t>(planes, 1));
}

json CampusRolloutService::Load(const std::string& id) {
  naim::SqliteStatement query(db_.get(), "SELECT document FROM campus_rollouts WHERE id = ?1");
  query.BindText(1, id);
  if (!query.StepRow()) return nullptr;
  return json::parse(Text(query.raw(), 0));
}

void CampusRolloutService::Save(const json& rollout, std::int64_t next_wave_at) {
  naim::SqliteStatement update(
      db_.get(),
      "INSERT INTO campus_rollouts(id, state, next_wave_at, created_at, document) "
      "VALUES(?1, ?2, ?3, ?4, ?5) ON CONFLICT(id) DO UPDATE SET state = excluded.state, "
      "next_wave_at = excluded.next_wave_at, document = excluded.document");
  update.BindText(1, rollout.at("id").get<std::string>());
  update.BindText(2, rollout.at("state").get<std::string>());
  update.BindInt64(3, next_wave_at);
  update.BindInt64(4, rollout.at("created_at").get<std::int64_t>());
  update.BindText(5, rollout.dump());
  update.StepDone();
}

// The rollout without the plane list: the planes can be thousands.
json CampusRolloutService::Public(const json& rollout) {
  json result = rollout;
  result["total"] = rollout.at("planes").size();
  result.erase("planes");
  return result;
}

json CampusRolloutService::Create(const json& body, const std::set<std::string>& office_planes,
                                  std::int64_t now_ms) {
  const auto text = body.value("text", json());
  if (!text.is_string() ||
      text.get<std::string>().find_first_not_of(" \t\r\n") == std::string::npos ||
      text.get<std::string>().size() > kMaxTextChars) {
    throw CampusRequestError(400, "invalid_text",
                             "text must be a non-empty string of at most " +
                                 std::to_string(kMaxTextChars) + " characters");
  }
  const auto planes = body.value("planes", json());
  if (!planes.is_array() || planes.empty() || planes.size() > kMaxPlanes) {
    throw CampusRequestError(400, "invalid_planes",
                             "planes must be an array of 1 to " + std::to_string(kMaxPlanes) +
                                 " plane names");
  }
  std::set<std::string> seen;
  json unknown = json::array();
  for (const auto& plane : planes) {
    if (!plane.is_string() || !seen.insert(plane.get<std::string>()).second) {
      throw CampusRequestError(400, "invalid_planes", "planes must be unique plane names");
    }
    if (!office_planes.contains(plane.get<std::string>())) unknown.push_back(plane);
  }
  if (!unknown.empty()) {
    throw CampusRequestError(400, "planes_without_office",
                             "each plane of a rollout must have an office",
                             json{{"planes", unknown}});
  }
  const json rollout{{"id", NewId()},
                     {"text", text},
                     {"planes", planes},
                     {"wave_percent", Percent(body, "wave_percent", 10, 1)},
                     {"max_failure_percent", Percent(body, "max_failure_percent", 20, 0)},
                     {"state", "running"},
                     {"reason", ""},
                     {"sent", 0},
                     {"failed", 0},
                     {"waves", json::array()},
                     {"created_at", now_ms},
                     {"updated_at", now_ms}};
  Save(rollout, now_ms);
  return Public(rollout);
}

json CampusRolloutService::List(int limit) {
  naim::SqliteStatement query(
      db_.get(), "SELECT document FROM campus_rollouts ORDER BY created_at DESC LIMIT ?1");
  query.BindInt(1, std::clamp(limit, 1, 100));
  json result = json::array();
  while (query.StepRow()) result.push_back(Public(json::parse(Text(query.raw(), 0))));
  return result;
}

json CampusRolloutService::Control(const std::string& id, const std::string& action,
                                   std::int64_t now_ms) {
  if (action != "pause" && action != "resume" && action != "stop") {
    throw CampusRequestError(404, "not_found", "unknown rollout action");
  }
  return InTransaction([&] {
    auto rollout = Load(id);
    if (rollout.is_null()) {
      throw CampusRequestError(404, "rollout_not_found", "rollout '" + id + "' not found");
    }
    const auto state = rollout.at("state").get<std::string>();
    std::string next;
    if (action == "pause" && state == "running") {
      next = "paused";
    } else if (action == "resume" && state == "paused") {
      next = "running";
    } else if (action == "stop" && (state == "running" || state == "paused")) {
      next = "stopped";
    } else {
      throw CampusRequestError(409, "rollout_state", "a " + state + " rollout cannot " + action);
    }
    rollout["state"] = next;
    rollout["reason"] = next == "running" ? "" : "operator " + action;
    rollout["updated_at"] = now_ms;
    Save(rollout, now_ms);
    return Public(rollout);
  });
}

bool CampusRolloutService::Pump(std::int64_t now_ms) {
  json rollout;
  {
    naim::SqliteStatement query(db_.get(),
                                "SELECT document FROM campus_rollouts WHERE state = 'running' "
                                "AND next_wave_at <= ?1 ORDER BY next_wave_at LIMIT 1");
    query.BindInt64(1, now_ms);
    if (!query.StepRow()) return false;
    rollout = json::parse(Text(query.raw(), 0));
  }
  // A copy: `rollout` is loaded again below.
  const json planes = rollout.at("planes");
  const auto total = planes.size();
  const auto sent = rollout.at("sent").get<std::size_t>();
  const auto size =
      std::min(WaveSize(total, rollout.at("wave_percent").get<int>()), total - sent);
  // The goals go out without a transaction: an office answer can take time.
  json failures = json::array();
  const json goal{{"text", rollout.at("text")}, {"origin", "campus-rollout"}};
  for (std::size_t index = sent; index < sent + size; ++index) {
    const auto plane = planes.at(index).get<std::string>();
    const auto response = offices_.Post(plane, "/goals", goal);
    if (response.status_code < 200 || response.status_code >= 300) {
      const auto code = PlaneOfficeService::ErrorCode(response);
      failures.push_back({{"plane", plane}, {"error", code.empty() ? "office_error" : code}});
    }
  }

  const auto id = rollout.at("id").get<std::string>();
  return InTransaction([&] {
    // The operator can pause or stop the rollout while the wave goes out:
    // the wave is counted and the new state stays.
    auto current = Load(id);
    const auto wave = current.at("waves").size() + 1;
    current["waves"].push_back({{"index", wave},
                                {"planes", size},
                                {"failed", failures.size()},
                                {"failures", failures},
                                {"at", now_ms}});
    current["sent"] = sent + size;
    current["failed"] = current.at("failed").get<std::size_t>() + failures.size();
    current["updated_at"] = now_ms;
    if (current.at("state") == "running") {
      if (sent + size >= total) {
        current["state"] = "done";
      } else if (failures.size() * 100 >
                 size * current.at("max_failure_percent").get<std::size_t>()) {
        current["state"] = "paused";
        current["reason"] = "wave " + std::to_string(wave) + ": " +
                            std::to_string(failures.size()) + " of " + std::to_string(size) +
                            " goals were refused";
      }
    }
    Save(current, now_ms + kWaveGapSeconds * 1000LL);
    return true;
  });
}

}  // namespace naim::controller

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <set>
#include <string>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "naim/control/campus/campus_office_client.h"

namespace naim::controller {

// Rollouts of the campus order desk: one goal for many planes, sent in waves.
// The first wave goes at once. The next wave goes kWaveGapSeconds after a
// wave in which the share of refused goals was not above the limit. A wave
// with more refused goals pauses the rollout. The rollouts live in the
// controller database, so they continue when the operator closes the page.
class CampusRolloutService final {
 public:
  static constexpr int kWaveGapSeconds = 10;
  static constexpr std::size_t kMaxPlanes = 5000;
  static constexpr std::size_t kMaxTextChars = 20000;

  CampusRolloutService(const std::string& db_path, const ICampusOfficeClient& offices);

  // body: {"text", "planes": [...], "wave_percent": 10, "max_failure_percent": 20}.
  // Each plane must be in `office_planes`.
  nlohmann::json Create(const nlohmann::json& body, const std::set<std::string>& office_planes,
                        std::int64_t now_ms);
  // The newest rollouts first.
  nlohmann::json List(int limit);
  // action: pause, resume or stop.
  nlohmann::json Control(const std::string& id, const std::string& action, std::int64_t now_ms);
  // Sends the next wave of the oldest rollout that is due. Returns false
  // when no rollout is due.
  bool Pump(std::int64_t now_ms);

  // The number of planes in one wave.
  static std::size_t WaveSize(std::size_t planes, int wave_percent);

 private:
  nlohmann::json Load(const std::string& id);
  void Save(const nlohmann::json& rollout, std::int64_t next_wave_at);
  // Runs `work` in BEGIN IMMEDIATE: the worker and a request do not change
  // one rollout at the same time. An exception rolls the work back.
  template <typename Work>
  auto InTransaction(Work&& work);
  void Execute(const std::string& sql);

  static nlohmann::json Public(const nlohmann::json& rollout);
  static std::string Text(sqlite3_stmt* statement, int column);
  static std::string NewId();
  static int Percent(const nlohmann::json& body, const char* key, int fallback, int minimum);

  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_;
  const ICampusOfficeClient& offices_;
};

}  // namespace naim::controller

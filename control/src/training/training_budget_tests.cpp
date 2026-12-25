#include "naim/control/training/training_budget.h"

#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <sqlite3.h>
#include <thread>

int training_budget_tests() {
  using naim::controller::TrainingBudgetConflict;
  using naim::controller::TrainingBudgetLedger;
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-budget-check-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto path = (root / "controller.sqlite").string();
  std::atomic<std::int64_t> now{1000000};
  const auto clock = [&] { return now.load(); };
  const auto check = [](bool ok, const char *message) {
    if (!ok)
      throw std::runtime_error(message);
  };
  const auto rejects = [&](auto operation, const char *message) {
    bool failed = false;
    try {
      operation();
    } catch (const std::exception &) {
      failed = true;
    }
    check(failed, message);
  };
  try {
    {
      const auto locked_path = (root / "initialization.sqlite").string();
      sqlite3 *raw = nullptr;
      const auto opened = sqlite3_open(locked_path.c_str(), &raw);
      std::unique_ptr<sqlite3, decltype(&sqlite3_close)> writer(raw,
                                                                sqlite3_close);
      check(opened == SQLITE_OK, "Cannot open the schema contention fixture");
      check(sqlite3_exec(writer.get(), "BEGIN IMMEDIATE", nullptr, nullptr,
                         nullptr) == SQLITE_OK,
            "Cannot hold the schema writer in the contention fixture");
      std::promise<void> entered;
      auto ready = entered.get_future();
      auto initialization = std::async(std::launch::async, [&] {
        entered.set_value();
        TrainingBudgetLedger contender(locked_path, clock);
        return contender.List(3, true).empty();
      });
      ready.wait();
      const auto waiting =
          initialization.wait_for(std::chrono::milliseconds(100));
      const auto committed =
          sqlite3_exec(writer.get(), "COMMIT", nullptr, nullptr, nullptr);
      check(committed == SQLITE_OK, "Cannot release the schema writer");
      check(
          initialization.get() && waiting == std::future_status::timeout,
          "Budget initialization did not wait for the existing schema writer");
    }
    TrainingBudgetLedger ledger(path, clock);
    {
      const auto shared = ledger.Create("Sequential checks", 24, 30, 43).at("id");
      const auto first = ledger.Reserve(shared, "earlier-reservation", "earlier-run",
                                        "earlier-check", "buildhost", 1, 12345678);
      ledger.Activate(first.at("id"), 101, "buildhost");
      ledger.Settle(first.at("id"), 101, 10593067, "earlier-final");
      const auto available = ledger.AvailableForRun(shared, "next-run", 24);
      check(available == 75806933 &&
                ledger.RunUsage("next-run", 24).at("remaining_gpu_ms") == 86400000,
            "a new check ignored compute charged by another run");
      check(ledger.AvailableForRun(shared, "next-run", 1) == 3600000,
            "shared availability bypassed the narrower run limit");
      const auto next = ledger.Reserve(shared, "next-reservation", "next-run",
                                       "next-check", "buildhost", 1, available);
      check(ledger.AvailableForRun(shared, "another-run", 24) == 0 &&
                ledger.Lease(next.at("id")).at("maximum_gpu_ms") == available,
            "a second check overreserved shared or fractional GPU time");
      ledger.CancelQueued(next.at("id"));
      check(ledger.AvailableForRun(shared, "next-run", 24) == available,
            "an unstarted check did not return the exact shared allowance");
    }
    const auto budget = ledger.Create("Complete workflow acceptance", 8, 3, 42);
    const std::string id = budget.at("id");
    check(budget.at("remaining_gpu_ms") == 28800000,
          "the shared allowance lost integer precision");
    check(ledger.List(99, false).empty() && ledger.List(3, false).size() == 1 &&
              ledger.List(42, false).size() == 1,
          "a budget lost its owner and creator visibility");
    {
      const auto pair_budget = ledger.Create("Paired LoRA", 0.01, 3, 42).at("id");
      rejects([&] {
        ledger.ReserveLoraPair(pair_budget, "pair/too-large", "pair-run",
                               "pair-job", "gpu-a", "gpu-b", 20000);
      }, "a pair was allowed to exceed the budget");
      check(!ledger.FindReservation("pair/too-large") &&
                !ledger.FindReservation("pair/too-large/peer"),
            "partial pair reservation was committed");
      const auto pair = ledger.ReserveLoraPair(pair_budget, "pair", "pair-run",
                                              "pair-job", "gpu-a", "gpu-b", 16000);
      check(pair.size() == 2 && pair[0].at("node_name") == "gpu-a" &&
                pair[1].at("node_name") == "gpu-b" &&
                ledger.Read(pair_budget).at("remaining_gpu_ms") == 4000 &&
                ledger.ReserveLoraPair(pair_budget, "pair", "pair-run",
                                       "pair-job", "gpu-a", "gpu-b", 16000) == pair,
            "a pair did not reserve both workers exactly once");
    }
    {
      const auto grouped = ledger.Create("Three-worker allowance", 0.02, 3, 42).at("id");
      const std::vector<std::pair<std::string, int>> members{
          {"gpu-a", 2}, {"gpu-b", 1}, {"gpu-c", 1}};
      rejects([&] {
        ledger.ReserveGroup(grouped, "failed-group", "run-g", "job-g", members, 20000);
      }, "a training group exceeded the total allowance");
      check(!ledger.FindReservation("failed-group") &&
                !ledger.FindReservation("failed-group/member/1"),
            "an over-budget group committed partial reservations");
      const auto leases = ledger.ReserveGroup(
          grouped, "group", "run-g", "job-g", members, 16000);
      check(leases.size() == 3 && leases[0].at("gpu_count") == 2 &&
                leases[0].at("maximum_gpu_ms") == 32000 &&
                leases[2].at("maximum_gpu_ms") == 16000 &&
                ledger.Read(grouped).at("remaining_gpu_ms") == 8000 &&
                ledger.ReserveGroup(grouped, "group", "run-g", "job-g", members, 16000) == leases,
            "group reservations did not account for all GPU devices");
    }
    auto lease = ledger.Reserve(id, "controller/run/action/0", "run", "action",
                                "buildhost", 1, 40000);
    const std::string lease_id = lease.at("id");
    check(ledger.Reserve(id, "controller/run/action/0", "run", "action", "buildhost",
                         1, 40000)
                  .at("id") == lease_id,
          "retrying dispatch allocated another reservation");
    rejects(
        [&] {
          ledger.Reserve(id, "controller/run/action/0", "run",
                         "different-action", "buildhost", 1, 40000);
        },
        "a repeated reservation key accepted different work");
    rejects([&] { ledger.Activate(lease_id, 12, "another-node"); },
            "another node activated a GPU lease");
    lease = ledger.Activate(lease_id, 12, "buildhost");
    const auto deadline = lease.at("deadline_ms");
    now += 1000;
    check(ledger.Activate(lease_id, 12, "buildhost").at("deadline_ms") == deadline,
          "retrying activation extended the GPU allocation window");
    rejects([&] { ledger.Activate(lease_id, 13, "buildhost"); },
            "another attempt reused an active GPU lease");
    ledger.Observe(lease_id, 12, 10000);
    ledger.Observe(lease_id, 12, 5000);
    auto totals = ledger.Read(id);
    check(totals.at("used_gpu_ms") == 10000 &&
              totals.at("reserved_gpu_ms") == 30000,
          "live GPU use was charged twice or moved backwards");
    rejects([&] { ledger.CancelQueued(lease_id); },
            "an active allocation was returned without GPU release");
    now += 40000;
    ledger.ExpireQueued();
    check(ledger.Lease(lease_id).at("confirmation_required") == true &&
              ledger.Read(id).at("confirmation_pending_count") == 1 &&
              ledger.Read(id).at("reserved_gpu_ms") == 30000,
          "an expired active allocation silently returned its reservation");
    rejects([&] { ledger.Activate(lease_id, 12, "buildhost"); },
            "an ended GPU window could start work again");
    rejects([&] { ledger.Settle(lease_id, 12, 9000, "final"); },
            "a final receipt reduced confirmed GPU use");
    ledger.Settle(lease_id, 12, 14000, "controller/worker/12/final");
    ledger.Settle(lease_id, 12, 14000, "controller/worker/12/final");
    check(ledger.Read(id).at("used_gpu_ms") == 14000 &&
              ledger.Read(id).at("reserved_gpu_ms") == 0,
          "a duplicate final receipt changed the experiment charge");
    rejects([&] { ledger.Settle(lease_id, 12, 15000, "other-receipt"); },
            "an incompatible final receipt replaced the ledger");
    {
      TrainingBudgetLedger reopened(path, clock);
      check(reopened.Read(id).at("used_gpu_ms") == 14000,
            "a controller restart lost GPU cost");
    }
    const auto waiting = ledger.Reserve(id, "queued-expiry", "run2", "action2",
                                        "buildhost", 1, 20000);
    now += 600001;
    ledger.ExpireQueued();
    check(
        ledger.Lease(waiting.at("id")).at("state") == "expired" &&
            ledger.Read(id).at("reserved_gpu_ms") == 0,
        "an unactivated expired reservation remained available for activation");
    rejects([&] { ledger.Activate(waiting.at("id"), 55, "buildhost"); },
            "an expired queued lease activated");
    rejects([&] { ledger.Increase(id, 7); },
            "a shared budget decrease bypassed the recorded limit");
    check(ledger.Increase(id, 9, 3).at("limit_gpu_ms") == 32400000,
          "an explicit budget increase was not saved");
    ledger.Increase(id, 9, 3);
    const auto changes = ledger.History(id);
    check(changes.size() == 2 && changes.front().at("actor_user_id") == 3 &&
              changes.front().at("event") == "increased" &&
              changes.front().at("previous_hours") == 8 &&
              changes.front().at("limit_hours") == 9,
          "the allowance audit lost its author, values or idempotence");

    // A durable worker record proves that Docker launch was never requested.
    for (const bool activated : {false, true}) {
      const std::string key =
          activated ? "lost-activation-response" : "unstarted-queued";
      const std::string unstarted =
          ledger.Reserve(id, key, "unstarted", key, "buildhost", 1, 20000).at("id");
      if (activated)
        ledger.Activate(unstarted, 91, "buildhost");
      rejects(
          [&] { ledger.ReleaseUnstarted(unstarted, 91, "other-node", key); },
          "another node returned an unstarted GPU reservation");
      auto released = ledger.ReleaseUnstarted(unstarted, 91, "buildhost", key);
      check(released.at("state") == "settled" &&
                released.at("charged_gpu_ms") == 0 &&
                released.at("assignment_id") == 91,
            "an unstarted GPU reservation did not settle at zero");
      ledger.ReleaseUnstarted(unstarted, 91, "buildhost", key);
      rejects([&] { ledger.ReleaseUnstarted(unstarted, 92, "buildhost", key); },
              "another assignment replayed an unstarted GPU receipt");
      rejects(
          [&] { ledger.ReleaseUnstarted(unstarted, 91, "buildhost", "changed"); },
          "a changed unstarted GPU receipt replaced the final receipt");
      rejects([&] { ledger.Activate(unstarted, 91, "buildhost"); },
              "a settled unstarted reservation activated again");
    }
    const std::string observed =
        ledger.Reserve(id, "observed-unstarted", "run", "job", "buildhost", 1, 20000)
            .at("id");
    ledger.Activate(observed, 93, "buildhost");
    ledger.Observe(observed, 93, 1);
    rejects([&] { ledger.ReleaseUnstarted(observed, 93, "buildhost", "invalid"); },
            "an unstarted receipt erased confirmed GPU allocation");
    ledger.Settle(observed, 93, 1, "confirmed");
    const std::string bound =
        ledger.Reserve(id, "bound-unstarted", "run", "job", "buildhost", 1, 20000)
            .at("id");
    ledger.RenewQueued(bound, 94, "buildhost", "job");
    rejects([&] { ledger.ReleaseUnstarted(bound, 95, "buildhost", "invalid"); },
            "another assignment returned a bound queued reservation");
    ledger.ReleaseUnstarted(bound, 94, "buildhost", "bound");

    const auto auto_budget =
        ledger.CreateForRun("Idempotent start", 1, 3, 42, "unique-run");
    check(ledger.CreateForRun("Idempotent start", 1, 3, 42, "unique-run")
                  .at("id") == auto_budget.at("id"),
          "a repeated Start created a second shared budget");
    rejects(
        [&] {
          ledger.CreateForRun("Idempotent start", 2, 3, 42, "unique-run");
        },
        "a repeated Start silently changed the allowance");
    const auto preparing =
        ledger.Reserve(auto_budget.at("id"), "long-input", "long-run",
                       "input-job", "buildhost", 2, 60000);
    now += 500000;
    ledger.RenewQueued(preparing.at("id"), 80, "buildhost", "input-job");
    rejects(
        [&] {
          ledger.RenewQueued(preparing.at("id"), 81, "buildhost", "input-job");
        },
        "another assignment renewed a queued GPU reservation");
    now += 500000;
    ledger.ExpireQueued();
    check(ledger.Lease(preparing.at("id")).at("state") == "queued",
          "a worker that still prepares inputs lost its GPU reservation");
    const auto preparing_active =
        ledger.Activate(preparing.at("id"), 80, "buildhost");
    now += 1000;
    ledger.RenewQueued(preparing.at("id"), 80, "buildhost", "input-job");
    check(ledger.Lease(preparing.at("id")).at("deadline_ms") ==
              preparing_active.at("deadline_ms"),
          "assignment heartbeat extended an active GPU deadline");
    ledger.Observe(preparing.at("id"), 80, 20000);
    check(ledger.RunUsage("long-run", 1).at("used_gpu_ms") == 20000 &&
              ledger.RunUsage("long-run", 1).at("reserved_gpu_ms") == 40000 &&
              ledger.RunUsage("different-run", 1).at("used_gpu_ms") == 0,
          "per-run cost included another run or charged live use twice");

    const std::string concurrent =
        ledger.Create("Concurrent reservations", 1, 3, 3).at("id");
    std::atomic<int> accepted{0}, conflicts{0};
    std::exception_ptr failure;
    std::mutex latch;
    const auto reserve = [&](const std::string &key) {
      try {
        TrainingBudgetLedger other(path, clock);
        other.Reserve(concurrent, key, key, key, "buildhost", 1, 2700000);
        ++accepted;
      } catch (const TrainingBudgetConflict &) {
        ++conflicts;
      } catch (...) {
        std::lock_guard<std::mutex> lock(latch);
        failure = std::current_exception();
      }
    };
    std::thread a(reserve, "a"), b(reserve, "b");
    a.join();
    b.join();
    if (failure)
      std::rethrow_exception(failure);
    check(accepted == 1 && conflicts == 1 &&
              ledger.Read(concurrent).at("reserved_gpu_ms") == 2700000,
          "concurrent controllers exceeded a shared experiment allowance");
    const std::string empty = ledger.Create("File-only work", 0, 3, 3).at("id");
    rejects(
        [&] {
          ledger.Reserve(empty, "no-gpu-budget", "run", "job", "buildhost", 1,
                         20000);
        },
        "a zero-GPU experiment accepted a GPU allocation");
    rejects(
        [&] {
          ledger.Create("Invalid", std::numeric_limits<double>::infinity(), 3,
                        3);
        },
        "an unbounded experiment allowance was accepted");
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
  return 0;
}

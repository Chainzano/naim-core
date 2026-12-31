#include "naim/control/interaction/durable_dispatch.h"
#include "naim/http/controller_request_context.h"
#include "naim/state/sqlite_store.h"

#include <sqlite3.h>
#include <random>
#include <thread>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Queue = naim::controller::InteractionDispatchQueue;
using DispatchError = naim::controller::InteractionDispatchError;
using RequestClass = naim::controller::InteractionRequestClass;
using naim::controller::AcquireDurable;
using naim::controller::ControllerRequestContext;
using naim::controller::RecoverDispatch;

void Check(bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

class TempFolder {
 public:
  TempFolder() {
    path = std::filesystem::temp_directory_path() /
           ("naim-dispatch-" + std::to_string(std::random_device{}()));
    Check(std::filesystem::create_directory(path), "Could not create fixture directory");
  }

  ~TempFolder() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }

  std::filesystem::path path;
};

struct Row {
  int64_t id;
  int64_t started;
  int64_t expires;
  std::string state;
  std::string work;
};

std::vector<Row> Rows(const std::string& path, const char* sql) {
  sqlite3* db = nullptr;
  const int opened = sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
  const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> handle(db, sqlite3_close);
  Check(opened == SQLITE_OK, "Could not read the journal");
  sqlite3_busy_timeout(db, 1000);

  sqlite3_stmt* statement = nullptr;
  const int prepared = sqlite3_prepare_v2(db, sql, -1, &statement, nullptr);
  const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> query(
      statement, sqlite3_finalize);
  Check(prepared == SQLITE_OK, sqlite3_errmsg(db));
  const auto text = [statement](int column) {
    return std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, column)));
  };
  std::vector<Row> rows;
  int result;
  while ((result = sqlite3_step(statement)) == SQLITE_ROW) {
    rows.push_back({sqlite3_column_int64(statement, 0), sqlite3_column_int64(statement, 1),
                    sqlite3_column_int64(statement, 2), text(3), text(4)});
  }
  Check(result == SQLITE_DONE, sqlite3_errmsg(db));
  return rows;
}

std::vector<Row> Journal(const std::string& path) {
  return Rows(path, "SELECT id,started,expires,state,work FROM dispatch_wait_v1 ORDER BY id");
}

class Recovery {
 public:
  explicit Recovery(const std::string& path)
      : worker_(RecoverDispatch(path, {}, shutdown_.get_token())) {}

  void Stop() {
    shutdown_.request_stop();
    worker_.join();
  }

 private:
  std::stop_source shutdown_;
  std::jthread worker_;
};

void WaitPending(const Queue& queue, std::size_t count) {
  const auto deadline = Clock::now() + 2s;
  while (queue.Pending() != count && Clock::now() < deadline) {
    std::this_thread::sleep_for(2ms);
  }
  Check(queue.Pending() == count, "Did not reach the queue handshake");
}

naim::HttpRequest Request(const std::string& key) {
  naim::HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/planes/test/interaction/chat/completions";
  request.headers["idempotency-key"] = key;
  request.headers["authorization"] = "Bearer synthetic-test-only";
  request.body = R"({"messages":[{"role":"user","content":"synthetic prompt"}]})";
  return request;
}

using Permit = std::shared_ptr<Queue::Permit>;

std::future<Permit> Enqueue(const std::shared_ptr<Queue>& queue, std::string path,
                            naim::HttpRequest request, Clock::time_point deadline) {
  return std::async(std::launch::async,
                    [queue, path = std::move(path), request = std::move(request), deadline] {
    const ControllerRequestContext::Scope context(request);
    return AcquireDurable(queue, path, "test", RequestClass::Background, deadline);
  });
}

void ExpectError(std::future<Permit>& result, int status, const char* code = nullptr) {
  try {
    (void)result.get();
  } catch (const DispatchError& error) {
    Check(error.status == status && (!code || error.code == code), error.what());
    return;
  }
  throw std::runtime_error("Expected a durable dispatch error");
}

Row StopWithWaiter(const std::string& path, const naim::HttpRequest& request,
                   Clock::time_point deadline) {
  Recovery recovery(path);
  const auto queue = std::make_shared<Queue>(
      naim::controller::InteractionDispatchMode::InteractivePriority, 1);
  auto hold = queue->Acquire(RequestClass::Interactive, deadline);
  auto pending = Enqueue(queue, path, request, deadline);
  WaitPending(*queue, 1);

  const auto live = Journal(path);
  Check(live.size() == 1 && live[0].state == "waiting" && live[0].work.empty(),
        "A pending chat must be recorded without its payload");
  recovery.Stop();
  ExpectError(pending, 503, "dispatch_restarting");
  Check(queue->Pending() == 0, "Shutdown left the cancelled in-memory waiter");
  const auto stopped = Journal(path);
  Check(stopped.size() == 1 && stopped[0].id == live[0].id &&
            stopped[0].state == "waiting" && stopped[0].started == live[0].started,
        "Shutdown did not preserve the pending journal row");
  return stopped[0];
}

void CheckRestartAndOrdering(const std::string& path) {
  const auto previous = Request("old-client");
  const auto saved = StopWithWaiter(path, previous, Clock::now() + 6s);
  std::this_thread::sleep_for(150ms);

  Recovery recovery(path);
  const auto detached = Journal(path);
  Check(detached.size() == 1 && detached[0].id == saved.id &&
            detached[0].state == "detached" && detached[0].expires == saved.expires,
        "Restart did not retain the old wait and its expiry");
  const auto queue = std::make_shared<Queue>(
      naim::controller::InteractionDispatchMode::InteractivePriority, 1);
  const auto deadline = Clock::now() + 4s;
  auto hold = queue->Acquire(RequestClass::Interactive, deadline);
  auto new_client = Enqueue(queue, path, Request("new-client"), deadline);
  WaitPending(*queue, 1);
  auto restored = Enqueue(queue, path, previous, deadline);
  WaitPending(*queue, 2);

  const auto waiting = Journal(path);
  Check(waiting.size() == 2 && waiting[0].id == saved.id &&
            waiting[0].started == saved.started && waiting[0].expires == saved.expires &&
            waiting[0].state == "waiting",
        "Reconnection reset the start or deadline or created a duplicate row");
  hold->Release();
  constexpr auto ready = std::future_status::ready;
  const bool restored_first = restored.wait_for(500ms) == ready;
  if (!restored_first && new_client.wait_for(0ms) == ready) {
    new_client.get()->Release();
  }
  Check(restored_first, "A new caller bypassed the older restored waiter");
  auto permit = restored.get();
  Check(permit && permit->wait_ms() >= 150 && new_client.wait_for(0ms) != ready,
        "The restored permit lost its prior wait time or queue exclusivity");
  const auto admitted = Journal(path);
  Check(admitted.size() == 1 && admitted[0].id != saved.id,
        "Admission did not remove the restored client's row");
  permit->Release();
  new_client.get()->Release();
  Check(Journal(path).empty(), "Admission left a stale journal row");
  recovery.Stop();
  std::cout << "PASS shutdown preservation, restart, original age, priority and admission cleanup\n";
}

void CheckRestartDeadline(const std::string& path) {
  const auto caller = Request("expires");
  StopWithWaiter(path, caller, Clock::now() + 1500ms);
  Recovery recovery(path);
  const auto queue = std::make_shared<Queue>(
      naim::controller::InteractionDispatchMode::InteractivePriority, 1);
  auto hold = queue->Acquire(RequestClass::Interactive, Clock::now() + 4s);
  auto pending = Enqueue(queue, path, caller, Clock::now() + 4s);
  WaitPending(*queue, 1);
  Check(pending.wait_for(2s) == std::future_status::ready,
        "Reconnection extended the original deadline");
  ExpectError(pending, 504);
  Check(queue->Pending() == 0 && Journal(path).empty(),
        "Deadline did not clean up the waiter and journal row");
  recovery.Stop();
  std::cout << "PASS original deadline and timeout cleanup after reconnect\n";
}

void CheckStartupPurge(const std::string& path) {
  const auto deadline = Clock::now() + 550ms;
  StopWithWaiter(path, Request("expires-offline"), deadline);
  std::this_thread::sleep_until(deadline + 30ms);
  Recovery recovery(path);
  Check(Journal(path).empty(), "Startup did not purge the expired offline waiter");
  recovery.Stop();
  std::cout << "PASS startup purge of an expired offline waiter\n";
}
}  // namespace

int durable_dispatch_tests() {
  const TempFolder folder;
  const auto path = (folder.path / "dispatch.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  CheckRestartAndOrdering(path);
  CheckRestartDeadline(path);
  CheckStartupPurge(path);
  return 0;
}

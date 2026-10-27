// Unit tests for the proxy plan status channel of
// ControllerConnectorService (customer side of the pair):
//   * RememberProxyPlanStatus (receive side, fed by HandleMessage when the
//     pair node reports its local plane status) stores the LAST status per
//     plane and notifies every waiter;
//   * GetProxyPlanStatus returns the last status, or an empty object when
//     nothing was ever reported;
//   * WaitProxyPlanStatus blocks until a TERMINAL phase ("running"/"failed")
//     arrives — this is the gate behind the delegated /start UI. On timeout
//     it returns the last non-terminal status (or empty) — it must never
//     fabricate success;
//   * WaitProxyPlanStatusStaged blocks until a "staged" ack OR a terminal
//     phase — used by the create-only path, which must not wait for the
//     model download / running phase to finish.
//
// Cross-thread wakeup (Remember on one thread must wake Wait on another) is
// exercised explicitly — a lost notification would silently turn every
// delegated create into a full-timeout wait.
#include <app/controller_connector_service.h>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <thread>

namespace {

using naim::controller::ControllerConnectorService;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// RememberProxyPlanStatus is a protected receive-side seam; expose it for
// the tests the same way the production WS handler (HandleMessage) calls it.
class StatusProbeService : public ControllerConnectorService {
public:
  StatusProbeService()
      : ControllerConnectorService(
            "/tmp/naim-proxy-status-probe.db",  // unused: no DB access
            "127.0.0.1",
            "node-status-probe",
            1,
            2) {}

  void Remember(const std::string& plane_name, const nlohmann::json& status) {
    RememberProxyPlanStatus(plane_name, status);
  }

protected:
  void resolvePing() override {}  // ctor seam: no connector ping in tests
};

long long ElapsedMs(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now() - start)
      .count();
}

// 1. Empty until the pair reports anything; then the last status is returned
//    verbatim (a later update replaces the earlier one).
void TestGetStatusEmptyUntilRemembered() {
  StatusProbeService service;
  const auto empty = service.GetProxyPlanStatus("plane-p1");
  Expect(empty.is_object() && empty.empty(),
         "no status reported yet -> GetProxyPlanStatus returns an empty object");
  service.Remember("plane-p1", {{"phase", "deploying"}, {"progress", 40}});
  const auto deploying = service.GetProxyPlanStatus("plane-p1");
  Expect(deploying.value("phase", "") == "deploying" &&
             deploying.value("progress", -1) == 40,
         "Remembered status is returned verbatim by GetProxyPlanStatus");
  service.Remember("plane-p1", {{"phase", "running"}});
  Expect(service.GetProxyPlanStatus("plane-p1").value("phase", "") == "running",
         "a later status replaces the earlier one (last-wins)");
}

// 2. A status that is ALREADY terminal when Wait() is called must return
//    immediately (no artificial delay): the pair finished before the user's
//    wait even started.
void TestWaitReturnsImmediatelyWhenAlreadyTerminal() {
  StatusProbeService service;
  service.Remember("plane-p2", {{"phase", "running"}});
  const auto start = std::chrono::steady_clock::now();
  const auto result = service.WaitProxyPlanStatus("plane-p2", std::chrono::seconds(30));
  const auto elapsed = ElapsedMs(start);
  Expect(result.value("phase", "") == "running",
         "Wait returns the already-terminal status");
  Expect(elapsed < 1000,
         "Wait on an already-terminal status must not block (returned in " +
             std::to_string(elapsed) + " ms)");
}

// 3. Timeout with a non-terminal status in hand returns THAT status (the
//    honest "still deploying" answer), not success and not empty. This is
//    the exact behavior that must never flip into a fabricated "ok": the
//    delegated /start UI decides from the phase field.
void TestWaitTimeoutReturnsLastNonTerminalStatus() {
  StatusProbeService service;
  service.Remember("plane-p3", {{"phase", "deploying"}, {"progress", 12}});
  const auto start = std::chrono::steady_clock::now();
  const auto result = service.WaitProxyPlanStatus("plane-p3",
                                                  std::chrono::milliseconds(250));
  const auto elapsed = ElapsedMs(start);
  Expect(result.value("phase", "") == "deploying",
         "timeout returns the last known (non-terminal) status, not success");
  Expect(result.value("progress", -1) == 12,
         "timeout preserves the full last status payload");
  Expect(elapsed >= 150,
         "Wait actually waited for the timeout before giving up (waited " +
             std::to_string(elapsed) + " ms)");
}

// 4. Timeout with NO status at all returns an empty object — the caller can
//    distinguish "pair never reported" from "pair reported deploying".
void TestWaitTimeoutWithNoStatusReturnsEmpty() {
  StatusProbeService service;
  const auto result =
      service.WaitProxyPlanStatus("plane-never-reported",
                                  std::chrono::milliseconds(150));
  Expect(result.is_object() && result.empty(),
         "timeout with no reported status -> empty object");
}

// 5. Cross-thread notification: the pair status arrives on the WS/io thread
//    (here: a background thread) while the HTTP handler blocks in Wait. The
//    condition_variable must wake the waiter promptly; a lost wakeup would
//    only be caught by the full timeout.
void TestWaitIsWokenByCrossThreadRemember() {
  StatusProbeService service;
  std::thread reporter([&service] {
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    service.Remember("plane-p5", {{"phase", "failed"}, {"error", "boom"}});
  });
  const auto start = std::chrono::steady_clock::now();
  const auto result = service.WaitProxyPlanStatus("plane-p5",
                                                  std::chrono::seconds(30));
  const auto elapsed = ElapsedMs(start);
  reporter.join();
  Expect(result.value("phase", "") == "failed" && result.value("error", "") == "boom",
         "terminal 'failed' status wakes the waiter with the full payload");
  Expect(elapsed < 5000,
         "waiter was woken by the notification, not by the timeout (waited " +
             std::to_string(elapsed) + " ms)");
}

// 6. The staged-ack variant (create-only path) is satisfied by a "staged"
//    field even though the phase is still non-terminal — the create must not
//    wait for the model download / running phase to finish.
void TestWaitStagedSatisfiedByStagedAck() {
  StatusProbeService service;
  service.Remember("plane-p6", {{"staged", true}, {"phase", "deploying"}});
  const auto start = std::chrono::steady_clock::now();
  const auto result = service.WaitProxyPlanStatusStaged(
      "plane-p6", std::chrono::milliseconds(2500));
  const auto elapsed = ElapsedMs(start);
  Expect(result.contains("staged") && result.at("staged").get<bool>(),
         "WaitStaged returns the staged ack");
  Expect(elapsed < 1000,
         "staged ack satisfies WaitStaged immediately (waited " +
             std::to_string(elapsed) + " ms)");
}

// 7. A plain non-terminal status WITHOUT a "staged" field must NOT satisfy
//    WaitStaged — otherwise a stale 'deploying' report would cut the
//    create-only wait short before staging actually happened.
void TestWaitStagedNotSatisfiedByPlainDeploying() {
  StatusProbeService service;
  service.Remember("plane-p7", {{"phase", "deploying"}});
  const auto start = std::chrono::steady_clock::now();
  const auto result = service.WaitProxyPlanStatusStaged(
      "plane-p7", std::chrono::milliseconds(200));
  const auto elapsed = ElapsedMs(start);
  Expect(result.value("phase", "") == "deploying",
         "non-staged non-terminal status is returned after the timeout");
  Expect(elapsed >= 120,
         "WaitStaged waited for the timeout (a 'deploying' report is not a "
         "staged ack; waited " +
             std::to_string(elapsed) + " ms)");
}

// 8. Both terminal phases (running AND failed) satisfy the plain Wait — the
//    UI shows a failure, it does not spin on a failed plan.
void TestWaitSatisfiedByFailedPhase() {
  StatusProbeService service;
  service.Remember("plane-p8", {{"phase", "failed"}, {"error", "disk full"}});
  const auto result = service.WaitProxyPlanStatus("plane-p8",
                                                  std::chrono::milliseconds(200));
  Expect(result.value("phase", "") == "failed",
         "'failed' is a terminal phase for WaitProxyPlanStatus");
}

}  // namespace

int controller_connector_proxy_status_wait_tests() {
  TestGetStatusEmptyUntilRemembered();
  TestWaitReturnsImmediatelyWhenAlreadyTerminal();
  TestWaitTimeoutReturnsLastNonTerminalStatus();
  TestWaitTimeoutWithNoStatusReturnsEmpty();
  TestWaitIsWokenByCrossThreadRemember();
  TestWaitStagedSatisfiedByStagedAck();
  TestWaitStagedNotSatisfiedByPlainDeploying();
  TestWaitSatisfiedByFailedPhase();
  std::printf("controller connector proxy plan status (wait semantics): OK\n");
  return 0;
}


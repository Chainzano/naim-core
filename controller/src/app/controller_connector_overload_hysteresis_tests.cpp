// Unit tests for the overload hysteresis of
// ControllerConnectorService::isOverload() — the gate that decides whether
// an incoming plane create/lifecycle request is delegated to the paired free
// node instead of executed locally.
//
// The contract under test:
//   * the NAIM_LOAD_OVERRIDE test seam (strtof + clamp to [0,1]) fully
//     bypasses real telemetry, so a node can be pinned overloaded/free
//     deterministically (this is what the delegation integration tests use);
//   * enter at load >= 0.5 (must stay aligned with the proxy's pairing
//     threshold), exit only at load < 0.4 — the hysteresis band in between
//     must NOT flap the classification back and forth;
//   * a valid override always wins over the NAIM_OVERLOAD coarse seam, and an
//     invalid/absent override falls through to NAIM_OVERLOAD / telemetry.
//
// No network, no DB, no threads: the probe subclass no-ops resolvePing()
// (the only ctor side effect) and isOverload() with a numeric override never
// touches the telemetry store.
#include <app/controller_connector_service.h>

#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// Restores the previous state of an environment variable on scope exit so
// test cases never leak load pins into the rest of the naim-tests process.
struct EnvGuard {
  const char* name;
  std::string previous;
  bool had_value = false;

  EnvGuard(const char* n, const char* value) : name(n) {
    if (const char* existing = std::getenv(name)) {
      had_value = true;
      previous = existing;
    }
    if (value != nullptr) {
      ::setenv(name, value, 1);
    } else {
      ::unsetenv(name);
    }
  }

  ~EnvGuard() {
    if (had_value) {
      ::setenv(name, previous.c_str(), 1);
    } else {
      ::unsetenv(name);
    }
  }
};

// Probes isOverload() without any ctor side effects: the base ctor only does
// field init + resolvePing(), which is a no-op here, and run() (the only
// thread/network starter) is never called.
class OverloadProbe : public naim::controller::ControllerConnectorService {
public:
  OverloadProbe()
      : naim::controller::ControllerConnectorService(
            "/tmp/naim-overload-hysteresis-probe.db",  // unused: no DB access
            "127.0.0.1",
            "node-hysteresis",
            1,
            2) {}

protected:
  void resolvePing() override {}  // ctor seam: no connector ping in tests
};

void ClearLoadSeams() {
  ::unsetenv("NAIM_LOAD_OVERRIDE");
  ::unsetenv("NAIM_OVERLOAD");
}

// 1. A pinned load at/above the enter threshold classifies the node as
//    overloaded immediately (no prior history needed).
void TestOverrideEntersOverloadAtThreshold() {
  ClearLoadSeams();
  {
    EnvGuard load("NAIM_LOAD_OVERRIDE", "0.5");
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    OverloadProbe probe;
    Expect(probe.isOverload(),
           "NAIM_LOAD_OVERRIDE=0.5 (enter threshold) classifies as overloaded");
  }
  {
    EnvGuard load("NAIM_LOAD_OVERRIDE", "0.9");
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    OverloadProbe probe;
    Expect(probe.isOverload(),
           "NAIM_LOAD_OVERRIDE=0.9 classifies as overloaded");
  }
}

// 2. Loads below the enter threshold must never classify a fresh node as
//    overloaded — including the whole [0, 0.5) range the proxy considers
//    "free enough to be paired with".
void TestOverrideBelowEnterStaysFree() {
  ClearLoadSeams();
  for (const char* value : {"0.0", "0.3", "0.4", "0.49"}) {
    EnvGuard load("NAIM_LOAD_OVERRIDE", value);
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    OverloadProbe probe;
    Expect(!probe.isOverload(),
           std::string("NAIM_LOAD_OVERRIDE=") + value +
               " stays below the enter threshold (0.5)");
  }
}

// 3. The hysteresis band: once overloaded, the classification must survive
//    loads that are still above the exit threshold (0.4) — including loads
//    that would NOT re-enter from a free state. This is the anti-flapping
//    property: without it, a node oscillating around 0.45 would bounce the
//    delegation decision on every request.
void TestHysteresisBandDoesNotFlap() {
  ClearLoadSeams();
  OverloadProbe probe;
  {
    EnvGuard load("NAIM_LOAD_OVERRIDE", "0.5");
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    Expect(probe.isOverload(), "enter at 0.5");
  }
  for (const char* value : {"0.5", "0.45", "0.41", "0.4"}) {
    EnvGuard load("NAIM_LOAD_OVERRIDE", value);
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    Expect(probe.isOverload(),
           std::string("already overloaded, load ") + value +
               " is >= exit threshold 0.4 (band: stays overloaded)");
  }
  {
    EnvGuard load("NAIM_LOAD_OVERRIDE", "0.39");
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    Expect(!probe.isOverload(),
           "load 0.39 < exit threshold 0.4 clears the overloaded flag");
  }
}

// 4. After exiting the overloaded state, re-entry requires the full enter
//    threshold again (the band is one-way out, not a shortcut back in).
void TestReentryRequiresFullThreshold() {
  ClearLoadSeams();
  OverloadProbe probe;
  {
    EnvGuard load("NAIM_LOAD_OVERRIDE", "0.5");
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    Expect(probe.isOverload(), "enter at 0.5");
  }
  {
    EnvGuard load("NAIM_LOAD_OVERRIDE", "0.39");
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    Expect(!probe.isOverload(), "exit below 0.4");
  }
  {
    EnvGuard load("NAIM_LOAD_OVERRIDE", "0.45");
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    Expect(!probe.isOverload(),
           "0.45 after exit must NOT re-enter (enter requires >= 0.5)");
  }
  {
    EnvGuard load("NAIM_LOAD_OVERRIDE", "0.5");
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    Expect(probe.isOverload(), "re-enter at the full 0.5 threshold");
  }
}

// 5. The override seam clamps parsed values to [0,1] before classification:
//    out-of-range numbers must not be treated as "no override".
void TestOverrideClampsOutOfRangeValues() {
  ClearLoadSeams();
  {
    EnvGuard load("NAIM_LOAD_OVERRIDE", "2.5");
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    OverloadProbe probe;
    Expect(probe.isOverload(),
           "NAIM_LOAD_OVERRIDE=2.5 clamps to 1.0 -> overloaded");
  }
  {
    EnvGuard load("NAIM_LOAD_OVERRIDE", "-0.5");
    EnvGuard coarse("NAIM_OVERLOAD", nullptr);
    OverloadProbe probe;
    Expect(!probe.isOverload(),
           "NAIM_LOAD_OVERRIDE=-0.5 clamps to 0.0 -> free");
  }
}

// 6. Seam precedence: a valid override always wins over NAIM_OVERLOAD, and an
//    invalid/absent override falls through to the NAIM_OVERLOAD coarse seam.
void TestSeamPrecedenceAndFallback() {
  ClearLoadSeams();
  {
    // Valid low override beats a hot NAIM_OVERLOAD pin.
    EnvGuard load("NAIM_LOAD_OVERRIDE", "0.1");
    EnvGuard coarse("NAIM_OVERLOAD", "1");
    OverloadProbe probe;
    Expect(!probe.isOverload(),
           "valid override (0.1) takes precedence over NAIM_OVERLOAD=1");
  }
  {
    // Garbage override -> invalid -> NAIM_OVERLOAD decides.
    EnvGuard load("NAIM_LOAD_OVERRIDE", "not-a-number");
    EnvGuard coarse("NAIM_OVERLOAD", "1");
    OverloadProbe probe;
    Expect(probe.isOverload(),
           "invalid override falls through to NAIM_OVERLOAD=1 -> overloaded");
  }
  {
    // No override at all -> NAIM_OVERLOAD decides.
    EnvGuard load("NAIM_LOAD_OVERRIDE", nullptr);
    EnvGuard coarse("NAIM_OVERLOAD", "1");
    OverloadProbe probe;
    Expect(probe.isOverload(), "NAIM_OVERLOAD=1 without override -> overloaded");
  }
  ClearLoadSeams();
}

}  // namespace

int controller_connector_overload_hysteresis_tests() {
  TestOverrideEntersOverloadAtThreshold();
  TestOverrideBelowEnterStaysFree();
  TestHysteresisBandDoesNotFlap();
  TestReentryRequiresFullThreshold();
  TestOverrideClampsOutOfRangeValues();
  TestSeamPrecedenceAndFallback();
  std::printf("controller connector overload hysteresis: OK\n");
  return 0;
}



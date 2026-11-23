#include "naim/planning/node_load.h"

#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

#include "naim/runtime/runtime_status.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void TestNormalizationClampsAndSanitizes() {
  naim::HostTotalTelemetryFrame frame;
  frame.cpu = std::nan("");
  frame.gpu = 1.5f;
  frame.disk = -0.25f;
  frame.min = 0.2f;
  frame.max = std::numeric_limits<float>::infinity();

  const auto snapshot =
      naim::ToNodeLoadSnapshot(frame, "node-a", /*observed_at_ms=*/123);
  Expect(snapshot.node_name == "node-a", "node name carried over");
  Expect(snapshot.observed_at_ms == 123, "observed_at carried over");
  Expect(snapshot.cpu == 0.0, "NaN normalized to 0 (no data)");
  Expect(snapshot.gpu == 1.0, "out-of-range clamped to 1");
  Expect(snapshot.disk == 0.0, "negative clamped to 0");
  Expect(snapshot.min > 0.199 && snapshot.min < 0.201,
         "in-range value preserved");
  Expect(snapshot.max == 0.0, "inf normalized to 0 (no data)");
  Expect(!snapshot.stale, "freshness flag defaults to false");
  std::cout << "ok: node-load-normalization\n";
}

void TestStatusJsonRoundTripAndMalformed() {
  naim::HostTotalTelemetryFrame frame;
  frame.cpu = 0.1f;
  frame.gpu = 0.2f;
  frame.disk = 0.3f;
  frame.min = 0.1f;
  frame.max = 0.3f;
  const auto wire = naim::SerializeHostTotalStatusJson(frame);

  const auto snapshot =
      naim::NodeLoadSnapshotFromStatusJson("node-b", wire, 456);
  Expect(snapshot.node_name == "node-b", "node name carried over");
  Expect(snapshot.observed_at_ms == 456, "observed_at carried over");
  Expect(snapshot.cpu > 0.099 && snapshot.cpu < 0.101 &&
             snapshot.gpu > 0.199 && snapshot.gpu < 0.201 &&
             snapshot.disk > 0.299 && snapshot.disk < 0.301,
         "roundtrip values preserved");

  const auto empty =
      naim::NodeLoadSnapshotFromStatusJson("node-c", "{}", 789);
  Expect(empty.cpu == 0.0 && empty.gpu == 0.0 && empty.disk == 0.0,
         "missing fields default to 0");

  const auto malformed =
      naim::NodeLoadSnapshotFromStatusJson("node-d", "not json", 789);
  Expect(malformed.cpu == 0.0 && malformed.max == 0.0,
         "malformed payload yields zeroed snapshot");

  const auto negative_wire =
      naim::NodeLoadSnapshotFromStatusJson("node-e",
                                           R"({"cpu":-1,"gpu":9,"disk":0})", 789);
  Expect(negative_wire.cpu == 0.0, "negative wire value sanitized");
  Expect(negative_wire.gpu == 1.0, "oversized wire value clamped");
  std::cout << "ok: node-load-status-json\n";
}

void TestDominantLoad() {
  naim::NodeLoadSnapshot snapshot;
  snapshot.cpu = 0.4;
  snapshot.gpu = 0.9;
  snapshot.disk = 0.2;
  Expect(naim::DominantLoad(snapshot) == 0.9, "dominant load is the max");

  snapshot.cpu = 0.7;
  snapshot.gpu = 0.0;
  snapshot.disk = 0.0;
  Expect(naim::DominantLoad(snapshot) == 0.7, "dominant load follows max");
  std::cout << "ok: node-load-dominant\n";
}

}  // namespace

int node_load_tests() {
  TestNormalizationClampsAndSanitizes();
  TestStatusJsonRoundTripAndMalformed();
  TestDominantLoad();
  return 0;
}

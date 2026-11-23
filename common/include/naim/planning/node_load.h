#pragma once

#include <cstdint>
#include <string>

namespace naim {

struct HostTotalTelemetryFrame;

// Canonical per-node load snapshot used by node selection.
//
// All load values are doubles in [0,1]. Non-finite or out-of-range input is
// normalized to 0, which means "no data", not "no load" — consumers must use
// the freshness policy (observed_at_ms / stale) to decide whether a snapshot
// can be trusted for ranking.
//
// The wire shape stays {cpu, gpu, disk, min, max} (see
// SerializeHostTotalStatusJson / DeserializeHostTotalStatusJson); the extra
// fields here are internal metadata and are never serialized.
struct NodeLoadSnapshot {
  std::string node_name;
  double cpu = 0;
  double gpu = 0;
  double disk = 0;
  double min = 0;
  double max = 0;
  // Unix millis of the telemetry frame this snapshot was built from; 0 means
  // "not freshness-classified" (e.g. a live aggregate).
  std::int64_t observed_at_ms = 0;
  // Filled by the freshness policy; false by default.
  bool stale = false;
};

// Canonical normalization of an aggregate telemetry frame into a snapshot:
// clamps to [0,1] and maps NaN/inf to 0. This is the single place that
// interprets HostTotalTelemetryFrame values; consumers (delegation slots,
// connector status) must go through it instead of reading the frame fields
// directly.
NodeLoadSnapshot ToNodeLoadSnapshot(const HostTotalTelemetryFrame& frame,
                                    const std::string& node_name,
                                    std::int64_t observed_at_ms);

// Interprets a stored {cpu,gpu,disk,min,max} status payload — the wire shape
// reported in the server-connector status_json. Malformed input yields a
// zeroed snapshot; no exceptions escape.
NodeLoadSnapshot NodeLoadSnapshotFromStatusJson(
    const std::string& node_name,
    const std::string& status_json,
    std::int64_t observed_at_ms);

// Dominant load: the max over {cpu, gpu, disk} — the value node selection
// ranks nodes by.
double DominantLoad(const NodeLoadSnapshot& snapshot);

}  // namespace naim

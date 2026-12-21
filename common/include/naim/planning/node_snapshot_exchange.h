#pragma once

#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace naim {

// Cross-controller per-node load snapshot exchange: the protocol shape,
// validation and versioning for peer-reported NodeLoadSnapshots.
//
// PEER-REPORTED LOAD IS UNTRUSTED DATA. A bug (or sabotage) on a peer can
// report load = 0 to attract work or load = 1 to deflect it. Validation
// (ValidatePeerNodeLoadReport) is the only gate between a peer's claims and
// any consumer: malformed claims are rejected and reported, never trusted,
// never crash, never select.
//
// Versioning: the report rides on the EXISTING cross-controller
// capabilities channel as an ADDITIVE field, so no wire contract breaks. An old peer simply does not send the field and the
// consumer keeps its controller-level fallback (available_slots); a new
// peer talking to an old consumer is harmless because the consumer ignores
// unknown fields. A consumer that meets an unsupported protocol version
// rejects the whole report and falls back the same way.

// Current protocol version of the per-node load report.
inline constexpr int kPeerNodeLoadProtocolVersion = 1;

// Default clock window for the observed_at_ms sanity gate: the same 60 s
// window the delegation capabilities exchange already applies to its own
// observed_at_ms (peer clock-skew tolerance, both directions).
inline constexpr std::int64_t kPeerNodeLoadWindowMs = 60000;

// Stable rejection reason codes: the part of PeerNodeLoadRejection::reason
// before the first space (implementation may append a human-readable
// detail after it).
namespace peer_node_load_reject {
inline constexpr const char* kRange = "range";          // load value not finite / not in [0,1] / inconsistent min-max
inline constexpr const char* kName = "name";            // node_name empty or malformed
inline constexpr const char* kTimestamp = "timestamp";  // observed_at_ms outside the clock window
inline constexpr const char* kVersion = "version";      // unsupported protocol_version
inline constexpr const char* kController = "controller";  // missing/empty controller_name
}  // namespace peer_node_load_reject

// One peer-reported node load. The wire shape is the canonical
// {cpu, gpu, disk, min, max} aggregate; observed_at_ms is on the PEER's
// clock, so consumers must sanity-check it against their own clock before
// trusting it for freshness.
struct PeerNodeLoad {
  std::string node_name;
  double cpu = 0.0;
  double gpu = 0.0;
  double disk = 0.0;
  double min = 0.0;
  double max = 0.0;
  // Unix millis, peer clock.
  std::int64_t observed_at_ms = 0;
};

// One peer's report: the peer's identity plus its per-node claims.
struct PeerNodeLoadReport {
  int protocol_version = kPeerNodeLoadProtocolVersion;
  // The reporting peer's identity, as the consumer knows it (the name or
  // alias used for routing to that controller).
  std::string controller_name;
  std::vector<PeerNodeLoad> nodes;
};

// One rejected node claim (for logging). node_name is empty when the whole
// report was rejected.
struct PeerNodeLoadRejection {
  std::string node_name;
  std::string reason;  // stable code + optional " detail"
};

// Outcome of validating a report: the accepted claims plus everything that
// was dropped and why. When report_rejected is true, accepted is empty and
// report_rejection_reason explains why the whole report was unusable
// (unsupported version, missing controller name, ...); the consumer falls
// back to the controller-level legacy path.
struct PeerNodeLoadValidationResult {
  std::vector<PeerNodeLoad> accepted;
  std::vector<PeerNodeLoadRejection> rejected;
  bool report_rejected = false;
  std::string report_rejection_reason;
};

// Pure validation (no clock, no IO, no exceptions). Checks, per claim:
//   - load values finite and within [0,1], min/max consistent with the
//     three dimensions;
//   - node_name sane (non-empty, bounded length) and EQUAL to the
//     report's controller_name — a node may only report its own load,
//     so a claim about another controller's identity is malformed;
//   - observed_at_ms within ±window_ms of now_ms (peer clock-skew gate;
//     pass kPeerNodeLoadWindowMs unless testing).
// At report level: protocol_version support, controller_name presence
// (an unsupported version or missing identity rejects the WHOLE report).
// Malformed claims land in `rejected` with a stable reason code (the part
// before the first space of PeerNodeLoadRejection::reason); they are
// never trusted and never thrown away silently.
PeerNodeLoadValidationResult ValidatePeerNodeLoadReport(
    const PeerNodeLoadReport& report, std::int64_t now_ms,
    std::int64_t window_ms);

// Wire codec (nlohmann::json — already a common dependency). Total on its
// input: Serialize never throws; Parse returns std::nullopt for malformed
// or non-object input instead of throwing.
nlohmann::json SerializePeerNodeLoadReport(const PeerNodeLoadReport& report);
std::optional<PeerNodeLoadReport> ParsePeerNodeLoadReport(
    const nlohmann::json& json);

}  // namespace naim
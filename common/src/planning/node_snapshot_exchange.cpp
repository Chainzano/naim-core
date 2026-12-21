#include "naim/planning/node_snapshot_exchange.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace naim {
namespace {

constexpr std::size_t kMaxNodeNameLength = 128;
constexpr std::size_t kMaxReportedNodes = 256;
// Tolerance for the min/max consistency check: producers compute min/max
// over the same three dimensions, so an honest report matches to within
// floating-point noise; anything beyond that is an inconsistent (possibly
// crafted) claim.
constexpr double kMinMaxTolerance = 1e-6;

bool InUnitRange(double value) {
  return std::isfinite(value) && value >= 0.0 && value <= 1.0;
}

bool SaneName(const std::string &name) {
  return !name.empty() && name.size() <= kMaxNodeNameLength;
}

// First dimension that fails the [0,1] range check; empty when all pass.
const char *OutOfRangeDimension(const PeerNodeLoad &node) {
  if (!InUnitRange(node.cpu))
    return "cpu";
  if (!InUnitRange(node.gpu))
    return "gpu";
  if (!InUnitRange(node.disk))
    return "disk";
  return {};
}

}  // namespace

PeerNodeLoadValidationResult ValidatePeerNodeLoadReport(
    const PeerNodeLoadReport &report, std::int64_t now_ms,
    std::int64_t window_ms) {
  PeerNodeLoadValidationResult result;

  // Report-level gates: an unsupported version or a missing reporting
  // identity makes the whole report unusable — the consumer falls back to
  // the controller-level legacy path.
  if (report.protocol_version != kPeerNodeLoadProtocolVersion) {
    result.report_rejected = true;
    result.report_rejection_reason =
        "version unsupported protocol_version=" +
        std::to_string(report.protocol_version);
    return result;
  }
  if (!SaneName(report.controller_name)) {
    result.report_rejected = true;
    result.report_rejection_reason =
        "controller missing or malformed controller_name";
    return result;
  }

  for (const auto &node : report.nodes) {
    // One stable reason per dropped claim (first failing check wins); a
    // claim is never partially trusted.
    std::string reason;
    if (node.node_name.empty())
      reason = "name empty node_name";
    else if (node.node_name.size() > kMaxNodeNameLength)
      reason = "name node_name too long";
    else if (node.node_name != report.controller_name)
      reason = "name node_name does not match the reporting controller";
    else if (const char *dimension = OutOfRangeDimension(node))
      reason =
          std::string(peer_node_load_reject::kRange) + " " + dimension +
          " outside [0,1] or not finite";
    else if (!InUnitRange(node.min) || !InUnitRange(node.max))
      reason = "range min/max outside [0,1] or not finite";
    else if (const double lo = std::min({node.cpu, node.gpu, node.disk});
             std::abs(node.min - lo) > kMinMaxTolerance) {
      reason = "range min inconsistent with cpu/gpu/disk";
    } else if (const double hi = std::max({node.cpu, node.gpu, node.disk});
               std::abs(node.max - hi) > kMinMaxTolerance) {
      reason = "range max inconsistent with cpu/gpu/disk";
    } else if (node.observed_at_ms < now_ms - window_ms ||
               node.observed_at_ms > now_ms + window_ms) {
      reason = "timestamp observed_at_ms outside the clock window";
    }
    if (!reason.empty()) {
      result.rejected.push_back({node.node_name, reason});
    } else {
      result.accepted.push_back(node);
    }
  }
  return result;
}

nlohmann::json SerializePeerNodeLoadReport(const PeerNodeLoadReport &report) {
  // Total on its input: non-finite values are sanitized to 0 before
  // encoding so the wire stays strict JSON (0 means "no data", never
  // "no load").
  const auto sanitize = [](double value) {
    return std::isfinite(value) ? value : 0.0;
  };
  nlohmann::json nodes = nlohmann::json::array();
  for (const auto &node : report.nodes) {
    nodes.push_back({
        {"node_name", node.node_name},
        {"cpu", sanitize(node.cpu)},
        {"gpu", sanitize(node.gpu)},
        {"disk", sanitize(node.disk)},
        {"min", sanitize(node.min)},
        {"max", sanitize(node.max)},
        {"observed_at_ms", node.observed_at_ms},
    });
  }
  return {{"version", report.protocol_version},
          {"controller_name", report.controller_name},
          {"nodes", nodes}};
}

std::optional<PeerNodeLoadReport> ParsePeerNodeLoadReport(
    const nlohmann::json &input) {
  // Structural codec only (semantics belong to ValidatePeerNodeLoadReport):
  // total on its input — malformed or non-object input yields nullopt, never
  // an exception. Bounded: a report is a small, well-formed object.
  try {
    if (!input.is_object())
      return std::nullopt;
    if (!input.contains("version") ||
        !input.at("version").is_number_integer())
      return std::nullopt;
    if (!input.contains("controller_name") ||
        !input.at("controller_name").is_string())
      return std::nullopt;
    if (!input.contains("nodes") || !input.at("nodes").is_array())
      return std::nullopt;
    const auto &nodes = input.at("nodes");
    if (nodes.size() > kMaxReportedNodes)
      return std::nullopt;

    PeerNodeLoadReport report;
    report.protocol_version = input.at("version").get<int>();
    report.controller_name = input.at("controller_name").get<std::string>();
    report.nodes.reserve(nodes.size());
    for (const auto &raw : nodes) {
      if (!raw.is_object())
        return std::nullopt;
      for (const char *field : {"node_name", "cpu", "gpu", "disk", "min",
                                "max", "observed_at_ms"}) {
        if (!raw.contains(field))
          return std::nullopt;
      }
      if (!raw.at("node_name").is_string())
        return std::nullopt;
      for (const char *field : {"cpu", "gpu", "disk", "min", "max"}) {
        if (!raw.at(field).is_number() ||
            !std::isfinite(raw.at(field).get<double>()))
          return std::nullopt;
      }
      if (!raw.at("observed_at_ms").is_number_integer())
        return std::nullopt;

      PeerNodeLoad node;
      node.node_name = raw.at("node_name").get<std::string>();
      node.cpu = raw.at("cpu").get<double>();
      node.gpu = raw.at("gpu").get<double>();
      node.disk = raw.at("disk").get<double>();
      node.min = raw.at("min").get<double>();
      node.max = raw.at("max").get<double>();
      node.observed_at_ms = raw.at("observed_at_ms").get<std::int64_t>();
      report.nodes.push_back(std::move(node));
    }
    return report;
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

}  // namespace naim

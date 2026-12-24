#include "naim/planning/node_snapshot_exchange.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::PeerNodeLoad MakeLoad(const std::string& name, double cpu, double gpu,
                            double disk, std::int64_t observed) {
  naim::PeerNodeLoad load;
  load.node_name = name;
  load.cpu = cpu;
  load.gpu = gpu;
  load.disk = disk;
  load.min = std::min({cpu, gpu, disk});
  load.max = std::max({cpu, gpu, disk});
  load.observed_at_ms = observed;
  return load;
}

naim::PeerNodeLoadReport MakeReport(const std::string& controller,
                                    std::vector<naim::PeerNodeLoad> nodes,
                                    int version = naim::kPeerNodeLoadProtocolVersion) {
  naim::PeerNodeLoadReport report;
  report.protocol_version = version;
  report.controller_name = controller;
  report.nodes = std::move(nodes);
  return report;
}

// Stable code = the part of the reason before the first space.
std::string ReasonCode(const std::string& reason) {
  return reason.substr(0, reason.find(' '));
}

void TestCodecRoundTrip() {
  const auto report = MakeReport(
      "ctrl-9",
      {MakeLoad("ctrl-9", 0.25, 0.5, 0.125, 1234567890123),
       MakeLoad("ctrl-9", 0.0, 0.0, 0.0, 1234567890000)});
  const auto wire = naim::SerializePeerNodeLoadReport(report);
  Expect(wire.is_object(), "wire is an object");
  Expect(wire.at("version").get<int>() == 1, "wire carries the version");
  Expect(wire.at("nodes").size() == 2, "wire carries every claim");

  const auto parsed = naim::ParsePeerNodeLoadReport(wire);
  Expect(parsed.has_value(), "round trip parses");
  Expect(parsed->protocol_version == report.protocol_version, "version kept");
  Expect(parsed->controller_name == report.controller_name,
         "controller name kept");
  Expect(parsed->nodes.size() == report.nodes.size(), "claim count kept");
  for (std::size_t i = 0; i < report.nodes.size(); ++i) {
    Expect(parsed->nodes[i].node_name == report.nodes[i].node_name &&
               parsed->nodes[i].cpu == report.nodes[i].cpu &&
               parsed->nodes[i].gpu == report.nodes[i].gpu &&
               parsed->nodes[i].disk == report.nodes[i].disk &&
               parsed->nodes[i].min == report.nodes[i].min &&
               parsed->nodes[i].max == report.nodes[i].max &&
               parsed->nodes[i].observed_at_ms == report.nodes[i].observed_at_ms,
           "claim " + std::to_string(i) + " round-trips");
  }

  // Empty node list is a valid (if empty) report: nothing to trust, the
  // consumer simply keeps its fallback.
  const auto empty = naim::ParsePeerNodeLoadReport(
      naim::SerializePeerNodeLoadReport(MakeReport("ctrl-9", {})));
  Expect(empty.has_value() && empty->nodes.empty(), "empty report parses");
  std::cout << "ok: peer-node-load-codec-round-trip\n";
}

void TestParseIsTotalAndBounded() {
  // Structural failures -> nullopt, never an exception.
  std::vector<nlohmann::json> bad;
  bad.push_back(nlohmann::json("report"));
  bad.push_back(nlohmann::json(5));
  bad.push_back(nlohmann::json::array());
  bad.push_back(nlohmann::json::object());
  bad.push_back(nlohmann::json({{"version", 1}}));  // missing fields
  bad.push_back(nlohmann::json({{"version", 1.5},
                                {"controller_name", "c"},
                                {"nodes", nlohmann::json::array()}}));
  bad.push_back(nlohmann::json({{"version", 1},
                                {"controller_name", 7},
                                {"nodes", nlohmann::json::array()}}));
  bad.push_back(nlohmann::json({{"version", 1},
                                {"controller_name", "c"},
                                {"nodes", "nope"}}));
  bad.push_back(nlohmann::json(
      {{"version", 1},
       {"controller_name", "c"},
       {"nodes", nlohmann::json::array({"not-an-object"})}}));
  {
    auto node = nlohmann::json::object();
    node["node_name"] = "c";
    bad.push_back(nlohmann::json(
        {{"version", 1}, {"controller_name", "c"}, {"nodes", {node}}}));
  }
  {
    auto node = nlohmann::json::object();
    node["node_name"] = "c";
    node["cpu"] = "0.5";  // a string, not a number
    node["gpu"] = 0.0;
    node["disk"] = 0.0;
    node["min"] = 0.0;
    node["max"] = 0.0;
    node["observed_at_ms"] = 1;
    bad.push_back(nlohmann::json(
        {{"version", 1}, {"controller_name", "c"}, {"nodes", {node}}}));
  }
  {
    auto node = nlohmann::json::object();
    node["node_name"] = "c";
    node["cpu"] = 0.5;
    node["gpu"] = 0.0;
    node["disk"] = 0.0;
    node["min"] = 0.0;
    node["max"] = 0.0;
    node["observed_at_ms"] = 1.5;  // not an integer
    bad.push_back(nlohmann::json(
        {{"version", 1}, {"controller_name", "c"}, {"nodes", {node}}}));
  }
  for (const auto& input : bad) {
    Expect(!naim::ParsePeerNodeLoadReport(input).has_value(),
           "malformed input yields nullopt: " + input.dump());
  }

  // An oversized report is bounded at parse time.
  nlohmann::json nodes = nlohmann::json::array();
  for (int i = 0; i < 257; ++i) {
    nodes.push_back({{"node_name", "c"}, {"cpu", 0.1}, {"gpu", 0.1},
                     {"disk", 0.1}, {"min", 0.1}, {"max", 0.1},
                     {"observed_at_ms", 1}});
  }
  const auto oversized =
      nlohmann::json({{"version", 1}, {"controller_name", "c"},
                      {"nodes", nodes}});
  Expect(!naim::ParsePeerNodeLoadReport(oversized).has_value(),
         "oversized report is rejected at parse time");
  std::cout << "ok: peer-node-load-parse-total-bounded\n";
}

void TestSerializeSanitizesNonFinite() {
  auto load = MakeLoad("ctrl-1", 0.1, 0.2, 0.3, 10);
  load.cpu = std::numeric_limits<double>::quiet_NaN();
  load.gpu = std::numeric_limits<double>::infinity();
  const auto wire =
      naim::SerializePeerNodeLoadReport(MakeReport("ctrl-1", {load}));
  // Total on its input: non-finite values are sanitized to 0, the wire
  // stays strict JSON, and the report survives a round trip.
  Expect(std::isfinite(wire.at("nodes")[0].at("cpu").get<double>()),
         "NaN does not reach the wire");
  Expect(std::isfinite(wire.at("nodes")[0].at("gpu").get<double>()),
         "infinity does not reach the wire");
  const auto parsed = naim::ParsePeerNodeLoadReport(wire);
  Expect(parsed.has_value(), "sanitized wire still parses");
  std::cout << "ok: peer-node-load-serialize-sanitizes\n";
}

void TestValidationAcceptsHonestReport() {
  const auto report = MakeReport(
      "ctrl-1", {MakeLoad("ctrl-1", 0.25, 0.5, 0.125, 1000000)});
  const auto result =
      naim::ValidatePeerNodeLoadReport(report, 1000000, naim::kPeerNodeLoadWindowMs);
  Expect(!result.report_rejected, "honest report is not rejected");
  Expect(result.rejected.empty(), "honest report has no rejections");
  Expect(result.accepted.size() == 1, "honest claim is accepted");

  // Window boundaries are inclusive (exactly ±window is accepted).
  const std::int64_t now = 1000000;
  for (const auto stamp : {now - naim::kPeerNodeLoadWindowMs,
                           now + naim::kPeerNodeLoadWindowMs, now}) {
    const auto boundary = MakeReport(
        "ctrl-1", {MakeLoad("ctrl-1", 0.1, 0.2, 0.3, stamp)});
    const auto checked = naim::ValidatePeerNodeLoadReport(
        boundary, 1000000, naim::kPeerNodeLoadWindowMs);
    Expect(checked.accepted.size() == 1 && checked.rejected.empty(),
           "stamp at the window boundary is accepted");
  }
  std::cout << "ok: peer-node-load-validation-accepts\n";
}

void TestValidationRejectsWholeReport() {
  for (const int version : {0, 2, -1}) {
    const auto result = naim::ValidatePeerNodeLoadReport(
        MakeReport("ctrl-1", {MakeLoad("ctrl-1", 0.1, 0.2, 0.3, 1000000)},
                   version),
        1000000, naim::kPeerNodeLoadWindowMs);
    Expect(result.report_rejected, "unsupported version rejects the report");
    Expect(result.accepted.empty(), "nothing from a rejected report is trusted");
    Expect(ReasonCode(result.report_rejection_reason) == "version",
           "stable version code");
  }
  const std::vector<std::string> controllers = {std::string{},
                                                std::string(200, 'x')};
  for (const std::string& controller : controllers) {
    const auto report = MakeReport(controller, {});
    const auto result =
        naim::ValidatePeerNodeLoadReport(report, 1000000,
                                         naim::kPeerNodeLoadWindowMs);
    Expect(result.report_rejected, "bad controller identity rejects the report");
    Expect(ReasonCode(result.report_rejection_reason) == "controller",
           "stable controller code");
  }
  std::cout << "ok: peer-node-load-validation-rejects-report\n";
}

void TestValidationRejectsClaims() {
  const std::int64_t now = 1000000;
  const std::string name = "ctrl-1";
  struct Case {
    naim::PeerNodeLoad load;
    const char* code;
  };
  const std::vector<Case> cases = {
      {MakeLoad("", 0.1, 0.2, 0.3, now), "name"},
      {MakeLoad(std::string(200, 'x'), 0.1, 0.2, 0.3, now), "name"},
      // A claim about another controller's identity is malformed: a node
      // may only report its own load.
      {MakeLoad("ctrl-other", 0.1, 0.2, 0.3, now), "name"},
      {MakeLoad(name, 1.5, 0.2, 0.3, now), "range"},
      {MakeLoad(name, -0.1, 0.2, 0.3, now), "range"},
      {MakeLoad(name, 0.1, 2.0, 0.3, now), "range"},
      {MakeLoad(name, 0.1, 0.2, -0.5, now), "range"},
      {MakeLoad(name, std::numeric_limits<double>::quiet_NaN(), 0.2, 0.3,
                now),
       "range"},
      {MakeLoad(name, std::numeric_limits<double>::infinity(), 0.2, 0.3, now),
       "range"},
      // Clock window: too old, unstamped, and too far in the future.
      {MakeLoad(name, 0.1, 0.2, 0.3, now - naim::kPeerNodeLoadWindowMs - 1),
       "timestamp"},
      {MakeLoad(name, 0.1, 0.2, 0.3, 0), "timestamp"},
      {MakeLoad(name, 0.1, 0.2, 0.3, now + naim::kPeerNodeLoadWindowMs + 1),
       "timestamp"},
  };
  for (const auto& c : cases) {
    const auto result = naim::ValidatePeerNodeLoadReport(
        MakeReport(name, {c.load}), now, naim::kPeerNodeLoadWindowMs);
    Expect(result.rejected.size() == 1 && result.accepted.empty(),
           "claim dropped: " + c.load.node_name + " " + c.code);
    Expect(ReasonCode(result.rejected[0].reason) == c.code,
           std::string("stable code: ") + c.code);
  }
  // min/max inconsistent with the three dimensions.
  {
    auto bad_min = MakeLoad(name, 0.1, 0.2, 0.3, now);
    bad_min.min = 0.9;  // higher than every dimension
    const auto result = naim::ValidatePeerNodeLoadReport(
        MakeReport(name, {bad_min}), now, naim::kPeerNodeLoadWindowMs);
    Expect(result.rejected.size() == 1 && result.accepted.empty(),
           "inconsistent min is rejected");
    Expect(ReasonCode(result.rejected[0].reason) == "range", "range code");

    auto bad_max = MakeLoad(name, 0.1, 0.2, 0.3, now);
    bad_max.max = -1.0;
    const auto max_result = naim::ValidatePeerNodeLoadReport(
        MakeReport(name, {bad_max}), now, naim::kPeerNodeLoadWindowMs);
    Expect(max_result.rejected.size() == 1, "out-of-range max is rejected");
    Expect(ReasonCode(max_result.rejected[0].reason) == "range", "range code");

    auto bad_max2 = MakeLoad(name, 0.1, 0.2, 0.3, now);
    bad_max2.max = 0.05;  // below the dominant dimension
    const auto max2_result = naim::ValidatePeerNodeLoadReport(
        MakeReport(name, {bad_max2}), now, naim::kPeerNodeLoadWindowMs);
    Expect(max2_result.rejected.size() == 1,
           "inconsistent max is rejected");
    Expect(ReasonCode(max2_result.rejected[0].reason) == "range", "range code");
  }
  std::cout << "ok: peer-node-load-validation-rejects-claims\n";
}

void TestValidationMixedReport() {
  const std::int64_t now = 1000000;
  const std::string name = "ctrl-1";
  auto good = MakeLoad(name, 0.1, 0.2, 0.3, now);
  auto out_of_range = MakeLoad(name, 5.0, 0.2, 0.3, now);
  auto stale = MakeLoad(name, 0.1, 0.2, 0.3, now - naim::kPeerNodeLoadWindowMs - 5000);
  const auto report =
      MakeReport(name, {good, out_of_range, stale});
  const auto result = naim::ValidatePeerNodeLoadReport(
      report, now, naim::kPeerNodeLoadWindowMs);
  Expect(!result.report_rejected, "mixed report is not rejected as a whole");
  Expect(result.accepted.size() == 1 && result.accepted[0].node_name == good.node_name &&
             result.accepted[0].cpu == good.cpu &&
             result.accepted[0].gpu == good.gpu &&
             result.accepted[0].disk == good.disk &&
             result.accepted[0].min == good.min &&
             result.accepted[0].max == good.max &&
             result.accepted[0].observed_at_ms == good.observed_at_ms,
         "the honest claim is still accepted");
  Expect(result.rejected.size() == 2, "both bad claims are dropped");
  Expect(ReasonCode(result.rejected[0].reason) == "range", "range code");
  Expect(ReasonCode(result.rejected[1].reason) == "timestamp",
         "timestamp code");
  std::cout << "ok: peer-node-load-validation-mixed\n";
}

}  // namespace

int peer_node_load_exchange_tests() {
  TestCodecRoundTrip();
  TestParseIsTotalAndBounded();
  TestSerializeSanitizesNonFinite();
  TestValidationAcceptsHonestReport();
  TestValidationRejectsWholeReport();
  TestValidationRejectsClaims();
  TestValidationMixedReport();
  return 0;
}

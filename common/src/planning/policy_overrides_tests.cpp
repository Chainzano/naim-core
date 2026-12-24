#include "naim/planning/node_selection_config.h"

#include <iostream>
#include <stdexcept>
#include <string>

namespace {

using Json = nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// An empty setting leaves every compile-time default untouched.
void TestDefaultsUntouched() {
  naim::NodeSelectionPolicyConfig selection;
  naim::LeaderPairingPolicyConfig pairing;
  naim::GossipCadenceConfig gossip;
  naim::ReadPolicyOverrides(Json::object(), &selection, &pairing, &gossip);
  Expect(selection.overload_threshold == naim::kDefaultOverloadThreshold,
         "the threshold default survives an empty setting");
  Expect(selection.max_snapshot_age_ms == 60000, "the freshness default");
  Expect(!selection.l2_enabled, "the L2 policy default is off");
  Expect(!selection.delegation_enabled, "the delegation toggle default is off");
  Expect(pairing.proposal_ttl_ms == 5 * 60 * 1000, "the ttl default");
  Expect(pairing.max_proposals == 256, "the journal cap default");
  Expect(pairing.max_proposals_per_requester == 8, "the quota default");
  Expect(pairing.max_outstanding_per_target == 8, "the reservation default");
  Expect(pairing.max_body_bytes == 64 * 1024, "the body cap default");
  Expect(pairing.pair_max_concurrent == 4, "the pairing concurrency default");
  Expect(pairing.pair_max_duration_ms == 24 * 60 * 60 * 1000,
         "the pairing duration default");
  Expect(gossip.interval_ms == 2000, "the gossip interval default");
  Expect(gossip.peers_per_round == 1, "the gossip fanout default");
  std::cout << "ok: policy-overrides-defaults\n";
}

// Partial overrides apply per knob; everything else keeps its default.
void TestPartialOverrides() {
  const Json overrides = {
      {"selection",
       {{"overload_threshold", 0.4},
        {"max_snapshot_age_ms", 45000},
        {"l2_enabled", true},
        {"delegation_enabled", true}}},
      {"pairing", {{"proposal_ttl_ms", 120000}}},
      {"gossip", {{"interval_ms", 1000}}}};
  naim::NodeSelectionPolicyConfig selection;
  naim::LeaderPairingPolicyConfig pairing;
  naim::GossipCadenceConfig gossip;
  naim::ReadPolicyOverrides(overrides, &selection, &pairing, &gossip);
  Expect(selection.overload_threshold == 0.4, "the threshold override applies");
  Expect(selection.max_snapshot_age_ms == 45000,
         "the freshness override applies");
  Expect(selection.l2_enabled, "the L2 override applies");
  Expect(selection.delegation_enabled, "the delegation toggle override applies");
  Expect(pairing.proposal_ttl_ms == 120000, "the ttl override applies");
  Expect(pairing.max_proposals == 256, "untouched fields keep defaults");
  Expect(gossip.interval_ms == 1000, "the gossip override applies");
  Expect(gossip.peers_per_round == 1, "untouched gossip field keeps default");
  std::cout << "ok: policy-overrides-partial\n";
}

// Wrong types and non-positive values are ignored, never crash.
void TestWrongTypesIgnored() {
  const Json overrides = {
      {"selection", {{"overload_threshold", "0.4"},
                     {"max_snapshot_age_ms", -5},
                     {"delegation_enabled", "yes"}}},
      {"pairing", {{"max_proposals", 0}, {"pair_max_concurrent", -1}}},
      {"gossip", {{"interval_ms", "fast"}}}};
  naim::NodeSelectionPolicyConfig selection;
  naim::LeaderPairingPolicyConfig pairing;
  naim::GossipCadenceConfig gossip;
  naim::ReadPolicyOverrides(overrides, &selection, &pairing, &gossip);
  Expect(selection.overload_threshold == naim::kDefaultOverloadThreshold,
         "a string threshold is ignored");
  Expect(selection.max_snapshot_age_ms == 60000, "a negative age is ignored");
  Expect(!selection.delegation_enabled, "a string toggle is ignored");
  Expect(pairing.max_proposals == 256, "a zero cap is ignored");
  Expect(pairing.pair_max_concurrent == 4, "a negative concurrency is ignored");
  Expect(gossip.interval_ms == 2000, "a non-numeric interval is ignored");
  std::cout << "ok: policy-overrides-wrong-types\n";
}

// Malformed settings (non-object, non-object sections) are ignored.
void TestMalformedIgnored() {
  naim::NodeSelectionPolicyConfig selection;
  naim::LeaderPairingPolicyConfig pairing;
  naim::GossipCadenceConfig gossip;
  naim::ReadPolicyOverrides(Json(nullptr), &selection, &pairing, &gossip);
  Expect(selection.overload_threshold == naim::kDefaultOverloadThreshold,
         "a null setting is ignored");
  const Json bad_sections = {{"selection", 5}, {"pairing", "x"}, {"gossip", 1.5}};
  naim::ReadPolicyOverrides(bad_sections, &selection, &pairing, &gossip);
  Expect(pairing.max_proposals == 256, "non-object sections are ignored");
  std::cout << "ok: policy-overrides-malformed\n";
}

// The plane-executor section parses independently of the other configs.
void TestPlaneExecutorOverrides() {
  naim::PlaneExecutorPolicyConfig plane_executors;
  naim::ReadPolicyOverrides(Json::object(), nullptr, nullptr, nullptr,
                            &plane_executors);
  Expect(plane_executors.operation == "llm.generate", "the operation default");
  Expect(plane_executors.slots_per_replica == 1, "the slots default");
  Expect(plane_executors.max_tokens == 8192, "the max_tokens default");
  Expect(plane_executors.max_planes == 32, "the plane cap default");
  Expect(plane_executors.allowed_user_ids.empty(), "the allowlist default");
  Expect(plane_executors.prepare_user_id == 0, "the prepare account default");
  Expect(plane_executors.prepare_key_id.empty(), "the prepare key default");

  const Json overrides = {
      {"plane_executors",
       {{"operation", "llm.infer"},
        {"slots_per_replica", 4},
        {"max_tokens", 4096},
        {"max_planes", 8},
        {"allowed_user_ids", Json::array({3, 7, -1})},
        {"prepare", {{"user_id", 3}, {"key_id", "key-1"}}}}}};
  naim::ReadPolicyOverrides(overrides, nullptr, nullptr, nullptr,
                            &plane_executors);
  Expect(plane_executors.operation == "llm.infer", "the operation override");
  Expect(plane_executors.slots_per_replica == 4, "the slots override");
  Expect(plane_executors.max_tokens == 4096, "the max_tokens override");
  Expect(plane_executors.max_planes == 8, "the plane cap override");
  Expect(plane_executors.allowed_user_ids == std::vector<int>({3, 7}),
         "the allowlist override keeps the positive ids");
  Expect(plane_executors.prepare_user_id == 3, "the prepare user override");
  Expect(plane_executors.prepare_key_id == "key-1", "the prepare key override");

  // Wrong values are ignored, never crash.
  const Json bad = {{"plane_executors",
                     {{"operation", 5},
                      {"slots_per_replica", 0},
                      {"max_tokens", -1},
                      {"allowed_user_ids", "x"},
                      {"prepare", {{"user_id", "three"}}}}}};
  naim::ReadPolicyOverrides(bad, nullptr, nullptr, nullptr, &plane_executors);
  Expect(plane_executors.operation == "llm.infer",
         "a non-string operation is ignored");
  Expect(plane_executors.slots_per_replica == 4,
         "a zero slots value is ignored");
  Expect(plane_executors.max_tokens == 4096,
         "a negative max_tokens is ignored");
  Expect(plane_executors.allowed_user_ids == std::vector<int>({3, 7}),
         "a non-array allowlist is ignored");
  Expect(plane_executors.prepare_user_id == 3,
         "a non-numeric prepare user is ignored");

  // The other sections still parse when the plane-executor pointer is null,
  // and vice versa.
  naim::NodeSelectionPolicyConfig selection;
  naim::LeaderPairingPolicyConfig pairing;
  naim::GossipCadenceConfig gossip;
  const Json mixed = {{"selection", {{"overload_threshold", 0.4}}},
                      {"plane_executors", {{"max_tokens", 2048}}}};
  naim::ReadPolicyOverrides(mixed, &selection, &pairing, &gossip);
  Expect(selection.overload_threshold == 0.4, "the selection section parses");
  naim::PlaneExecutorPolicyConfig defaults;
  naim::ReadPolicyOverrides(mixed, &selection, &pairing, &gossip,
                            &defaults);
  Expect(defaults.max_tokens == 2048, "the plane-executor section parses");
  std::cout << "ok: policy-overrides-plane-executors\n";
}

}  // namespace

int policy_overrides_tests() {
  TestDefaultsUntouched();
  TestPartialOverrides();
  TestWrongTypesIgnored();
  TestMalformedIgnored();
  TestPlaneExecutorOverrides();
  return 0;
}
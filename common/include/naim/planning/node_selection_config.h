#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/planning/node_load.h"

namespace naim {

// THE single source of the overload threshold (selection plan task 11): the
// policy config defaults to it and every consumer that cannot plumb a config
// instance reads this instead of copying a literal.
inline constexpr double kDefaultOverloadThreshold = 0.5;

// Runtime kill switch for the leader-driven pairing path, stored in the
// controller settings table. Absent or any value other than "false" means
// enabled; flipping it to "false" and restarting the controller disables the
// pairing consumer without a code rollback (rollout plan).
inline constexpr const char kLeaderPairingSettingKey[] =
    "delegation_leader_pairing_enabled";

// Runtime kill switch for the plane-derived local executors, stored in the
// controller settings table. Absent or any value other than "false" means
// enabled; flipping it to "false" and restarting the controller disables the
// derived-executor catalog without a code rollback (same pattern as the
// leader-pairing switch above).
inline constexpr const char kPlaneExecutorsSettingKey[] =
    "delegation_plane_executors_enabled";

// Configuration of the node-selection policy stack. Plain data, no
// behavior: the controller maps its own settings into this struct, and the
// SAME struct (or its fields) is shared by every consumer that must agree
// on the policy — the L2 policy, the connector's free/overload state and
// delegation's slot derivation (task 11: one policy, one threshold source).
struct NodeSelectionPolicyConfig {
  // Global (L2) selection across controllers. Default off: with L2 off,
  // every consumer keeps exactly the local behavior (task 09 regression
  // requirement).
  bool l2_enabled = false;
  // Dominant load at/above which a node is overloaded. THE single source of
  // the threshold — derive states with IsNodeOverloaded instead of copying
  // the constant anywhere else (no second copy is allowed to exist).
  double overload_threshold = kDefaultOverloadThreshold;
  // Maximum age of a snapshot the policy will rank; anything older is
  // stale and never treated as "free".
  std::int64_t max_snapshot_age_ms = 60000;
  // On equal load, prefer the local controller's nodes.
  bool local_first_on_tie = true;
  // Per-consumer toggles (reserved for the L2 consumers). Default off:
  // a consumer only uses L2 when its toggle and l2_enabled are both on.
  bool delegation_enabled = false;
  bool connector_enabled = false;
  bool placement_enabled = false;
};

// The overload predicate shared by every consumer of the policy: the
// single place that interprets an overload threshold against a snapshot's
// dominant load (max of cpu/gpu/disk).
inline bool IsNodeOverloaded(const NodeLoadSnapshot& snapshot,
                             double overload_threshold) {
  return overload_threshold >= 0.0 &&
         DominantLoad(snapshot) >= overload_threshold;
}

// Runtime knobs for the leader-driven delegation routes: the journal budgets
// and the pairing policy the leader hands to a target. The defaults equal the
// historical compile-time constants; operators override them through the
// `controller_policy.v1` controller setting (see ReadPolicyOverrides).
struct LeaderPairingPolicyConfig {
  std::int64_t proposal_ttl_ms = 5 * 60 * 1000;
  std::size_t max_proposals = 256;
  std::size_t max_proposals_per_requester = 8;
  std::size_t max_outstanding_per_target = 8;
  std::size_t max_body_bytes = 64 * 1024;
  int pair_max_concurrent = 4;
  std::int64_t pair_max_duration_ms = 24 * 60 * 60 * 1000;
};

// Runtime knobs for the plane-derived local executors: the operation the
// catalog advertises for every eligible plane, the request-contract bounds,
// the submit allowlist and the local preparation account. The defaults are
// safe: preparation stays disabled until an executor account is configured
// (only running planes are then usable), and the allowlist falls back to
// every enabled local admin user. Operators override them through the
// `controller_policy.v1` controller setting (section "plane_executors").
struct PlaneExecutorPolicyConfig {
  // The operation (family.subop) the catalog advertises for planes.
  std::string operation = "llm.generate";
  // Delegation slots per inference replica of a plane (the replica count is
  // the product; the result is clamped to the profile bound 1..32).
  int slots_per_replica = 1;
  // Upper bound of the derived request schema's `max_tokens` field.
  int max_tokens = 8192;
  // Upper bound of the derived executor count per controller.
  std::size_t max_planes = 32;
  // Explicit submit allowlist; empty = every enabled local admin user.
  std::vector<int> allowed_user_ids;
  // The local executor account the derived preparation (start_plane) runs
  // under. Unset (user <= 0 or an empty key) = preparation disabled, so a
  // stopped plane never advertises prepare_allowed.
  int prepare_user_id = 0;
  std::string prepare_key_id;
};

// Gossip exchange cadence: background round interval and peers per round.
struct GossipCadenceConfig {
  std::int64_t interval_ms = 2000;
  std::size_t peers_per_round = 1;
};

// The single settings key carrying partial JSON overrides for the configs
// above, e.g.
//   {"selection": {"overload_threshold": 0.4, "max_snapshot_age_ms": 45000},
//    "pairing": {"proposal_ttl_ms": 120000},
//    "gossip": {"interval_ms": 1000},
//    "plane_executors": {"operation": "llm.generate",
//                        "prepare": {"user_id": 3, "key_id": "..."}}}
// Missing keys, wrong types and unknown sections keep the base value, so an
// operator can override exactly one knob without touching the others.
inline constexpr const char kPolicyOverridesSettingKey[] =
    "controller_policy.v1";

// Applies partial JSON overrides onto `base` (total: never throws; a missing
// key, a wrong type or a non-positive value keeps the base field). The
// lookups use find/contains: the const operator[] of nlohmann asserts on a
// missing key.
inline NodeSelectionPolicyConfig NodeSelectionPolicyFromJson(
    const nlohmann::json& overrides, const NodeSelectionPolicyConfig& base) {
  NodeSelectionPolicyConfig out = base;
  if (!overrides.is_object())
    return out;
  const auto get = [&overrides](const char* key) {
    const auto it = overrides.find(key);
    return it != overrides.end() ? *it : nlohmann::json::object();
  };
  if (get("overload_threshold").is_number())
    out.overload_threshold = get("overload_threshold").get<double>();
  if (get("max_snapshot_age_ms").is_number() &&
      get("max_snapshot_age_ms").get<std::int64_t>() > 0)
    out.max_snapshot_age_ms = get("max_snapshot_age_ms").get<std::int64_t>();
  if (get("l2_enabled").is_boolean())
    out.l2_enabled = get("l2_enabled").get<bool>();
  if (get("delegation_enabled").is_boolean())
    out.delegation_enabled = get("delegation_enabled").get<bool>();
  if (get("local_first_on_tie").is_boolean())
    out.local_first_on_tie = get("local_first_on_tie").get<bool>();
  return out;
}

inline LeaderPairingPolicyConfig LeaderPairingPolicyFromJson(
    const nlohmann::json& overrides, const LeaderPairingPolicyConfig& base) {
  LeaderPairingPolicyConfig out = base;
  if (!overrides.is_object())
    return out;
  const auto get = [&overrides](const char* key) {
    const auto it = overrides.find(key);
    return it != overrides.end() ? *it : nlohmann::json::object();
  };
  const auto positive = [](const nlohmann::json& value) {
    return value.is_number() && value.get<double>() > 0;
  };
  if (positive(get("proposal_ttl_ms")))
    out.proposal_ttl_ms = get("proposal_ttl_ms").get<std::int64_t>();
  if (positive(get("max_proposals")))
    out.max_proposals = get("max_proposals").get<std::size_t>();
  if (positive(get("max_proposals_per_requester")))
    out.max_proposals_per_requester =
        get("max_proposals_per_requester").get<std::size_t>();
  if (positive(get("max_outstanding_per_target")))
    out.max_outstanding_per_target =
        get("max_outstanding_per_target").get<std::size_t>();
  if (positive(get("max_body_bytes")))
    out.max_body_bytes = get("max_body_bytes").get<std::size_t>();
  if (positive(get("pair_max_concurrent")))
    out.pair_max_concurrent = get("pair_max_concurrent").get<int>();
  if (positive(get("pair_max_duration_ms")))
    out.pair_max_duration_ms = get("pair_max_duration_ms").get<std::int64_t>();
  return out;
}

inline PlaneExecutorPolicyConfig PlaneExecutorPolicyFromJson(
    const nlohmann::json& overrides, const PlaneExecutorPolicyConfig& base) {
  PlaneExecutorPolicyConfig out = base;
  if (!overrides.is_object())
    return out;
  const auto get = [&overrides](const char* key) {
    const auto it = overrides.find(key);
    return it != overrides.end() ? *it : nlohmann::json::object();
  };
  if (get("operation").is_string() &&
      !get("operation").get<std::string>().empty())
    out.operation = get("operation").get<std::string>();
  if (get("slots_per_replica").is_number() &&
      get("slots_per_replica").get<int>() > 0)
    out.slots_per_replica = get("slots_per_replica").get<int>();
  if (get("max_tokens").is_number() && get("max_tokens").get<int>() > 0)
    out.max_tokens = get("max_tokens").get<int>();
  if (get("max_planes").is_number() && get("max_planes").get<std::size_t>() > 0)
    out.max_planes = get("max_planes").get<std::size_t>();
  if (get("allowed_user_ids").is_array()) {
    std::vector<int> users;
    for (const auto& user : get("allowed_user_ids"))
      if (user.is_number_integer() && user.get<int>() > 0)
        users.push_back(user.get<int>());
    if (!users.empty())
      out.allowed_user_ids = std::move(users);
  }
  if (get("prepare").is_object()) {
    const auto& prepare = get("prepare");
    const auto user = prepare.find("user_id");
    if (user != prepare.end() && user->is_number_integer() &&
        user->get<int>() > 0)
      out.prepare_user_id = user->get<int>();
    const auto key = prepare.find("key_id");
    if (key != prepare.end() && key->is_string())
      out.prepare_key_id = key->get<std::string>();
  }
  return out;
}

inline GossipCadenceConfig GossipCadenceFromJson(
    const nlohmann::json& overrides, const GossipCadenceConfig& base) {
  GossipCadenceConfig out = base;
  if (!overrides.is_object())
    return out;
  const auto get = [&overrides](const char* key) {
    const auto it = overrides.find(key);
    return it != overrides.end() ? *it : nlohmann::json::object();
  };
  if (get("interval_ms").is_number() &&
      get("interval_ms").get<std::int64_t>() > 0)
    out.interval_ms = get("interval_ms").get<std::int64_t>();
  if (get("peers_per_round").is_number() &&
      get("peers_per_round").get<std::int64_t>() > 0)
    out.peers_per_round = get("peers_per_round").get<std::size_t>();
  return out;
}

// Reads the configs out of the `controller_policy.v1` setting value
// (absent, malformed or empty -> the base defaults stay untouched). Every
// config pointer is optional: a null pointer skips its section, so a caller
// can read exactly the configs it cares about.
inline void ReadPolicyOverrides(
    const nlohmann::json& setting, NodeSelectionPolicyConfig* selection,
    LeaderPairingPolicyConfig* pairing, GossipCadenceConfig* gossip,
    PlaneExecutorPolicyConfig* plane_executors = nullptr) {
  if (!setting.is_object())
    return;
  const auto section = [&setting](const char* key) {
    const auto it = setting.find(key);
    return (it != setting.end() && it->is_object()) ? *it
                                                    : nlohmann::json::object();
  };
  if (selection != nullptr)
    *selection =
        NodeSelectionPolicyFromJson(section("selection"), *selection);
  if (pairing != nullptr)
    *pairing = LeaderPairingPolicyFromJson(section("pairing"), *pairing);
  if (gossip != nullptr)
    *gossip = GossipCadenceFromJson(section("gossip"), *gossip);
  if (plane_executors != nullptr)
    *plane_executors =
        PlaneExecutorPolicyFromJson(section("plane_executors"), *plane_executors);
}

}  // namespace naim
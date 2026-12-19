#include "naim/control/skills/plane_skill_egress_grant_service.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

#include "naim/control/browsing/plane_browsing_service.h"
#include "naim/control/skills/plane_skill_catalog_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

namespace {

using nlohmann::json;

constexpr std::int64_t kMaxGrantMs = 366LL * 24 * 60 * 60 * 1000;
constexpr std::size_t kMaxEnvelopeBytes = 64 * 1024;
constexpr int kRevokeTimeoutMs = 10000;

std::int64_t NowEpochMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

void Invalid(const std::string &message) { throw std::invalid_argument(message); }

const json &Field(const json &object, const char *name) {
  if (!object.is_object() || !object.contains(name)) {
    Invalid(std::string("the grant has no ") + name);
  }
  return object.at(name);
}

std::string Text(const json &object, const char *name, std::size_t max_bytes) {
  const auto &value = Field(object, name);
  if (!value.is_string() || value.get_ref<const std::string &>().empty() ||
      value.get_ref<const std::string &>().size() > max_bytes) {
    Invalid(std::string("the grant field ") + name + " is not a valid string");
  }
  return value.get<std::string>();
}

std::int64_t Integer(const json &object, const char *name) {
  const auto &value = Field(object, name);
  if (!value.is_number_integer()) {
    Invalid(std::string("the grant field ") + name + " is not an integer");
  }
  return value.get<std::int64_t>();
}

json GrantJson(const naim::SkillEgressGrantRecord &grant, std::int64_t now_ms) {
  const auto egress = json::parse(grant.egress_json, nullptr, false);
  return json{{"grant_id", grant.grant_id},
              {"skill_id", grant.skill_id},
              {"package_sha256", grant.package_sha256},
              {"egress", egress.is_discarded() ? json::array() : egress},
              {"issuer_device_id", grant.issuer_device_id},
              {"issuer_principal", grant.issuer_principal},
              {"expires_at_ms", grant.expires_at_ms},
              {"created_at", grant.created_at},
              {"revoked_at", grant.revoked_at},
              {"active", grant.revoked_at.empty() && grant.expires_at_ms > now_ms}};
}

// The current version of an attached skill.
naim::SkillVersionRecord CurrentVersion(naim::ControllerStore &store,
                                        const std::string &plane_name,
                                        const std::string &skill_id) {
  const auto desired_state = store.LoadDesiredState(plane_name);
  if (!desired_state.has_value()) {
    throw PlaneSkillCatalogService::NotFound("plane '" + plane_name + "' not found");
  }
  const auto &ids = desired_state->skills.has_value()
                        ? desired_state->skills->factory_skill_ids
                        : std::vector<std::string>{};
  if (std::find(ids.begin(), ids.end(), skill_id) == ids.end()) {
    throw PlaneSkillCatalogService::NotFound("skill '" + skill_id +
                                             "' is not attached to plane '" + plane_name + "'");
  }
  const auto records = store.LoadPlaneSkillCatalog(plane_name, {skill_id});
  if (records.empty() || !records.front().current.has_value()) {
    throw PlaneSkillCatalogService::NotFound("skill '" + skill_id + "' has no current version");
  }
  return *records.front().current;
}

} // namespace

json PlaneSkillEgressGrantService::List(const std::string &db_path,
                                        const std::string &plane_name,
                                        const std::string &skill_id,
                                        const std::string &owner) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  CurrentVersion(store, plane_name, skill_id);
  const auto now_ms = NowEpochMs();
  json grants = json::array();
  for (const auto &grant : store.LoadSkillEgressGrants(plane_name, skill_id)) {
    if (grant.owner_principal == owner) grants.push_back(GrantJson(grant, now_ms));
  }
  return json{{"grants", std::move(grants)}};
}

json PlaneSkillEgressGrantService::Add(const std::string &db_path,
                                       const std::string &plane_name,
                                       const std::string &skill_id,
                                       const json &payload,
                                       const std::string &owner) const {
  if (owner.empty()) throw Forbidden("a grant needs an authenticated owner");
  if (!payload.is_object() || payload.size() != 1 || !payload.contains("meshApproval") ||
      !payload.at("meshApproval").is_object()) {
    Invalid("the body is {\"meshApproval\": <the signed device envelope>}");
  }
  const auto &proof = payload.at("meshApproval");
  if (proof.dump().size() > kMaxEnvelopeBytes) Invalid("the grant envelope is too large");
  const auto issuer = Text(proof, "sourceDeviceId", 256);
  const auto created_ms = Integer(proof, "createdAtEpochMs");
  const auto &release = Field(Field(Field(proof, "payload"), "approval"), "egressRelease");
  if (Text(release, "plane", 256) != plane_name) Invalid("the grant names another plane");
  const auto issuer_principal = Text(release, "principal", 256);
  const auto nonce = Text(release, "nonce", 256);
  const auto &operations = Field(release, "operations");
  if (!operations.is_array() || operations.size() != 1) {
    Invalid("a grant has exactly one operation");
  }
  const auto &operation = operations.front();
  if (Text(operation, "kind", 64) != "skill.egress_grant") {
    Invalid("the grant operation kind is not skill.egress_grant");
  }
  if (Text(operation, "skillId", 256) != skill_id) Invalid("the grant names another skill");

  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto version = CurrentVersion(store, plane_name, skill_id);
  const auto declared = json::parse(version.egress_json, nullptr, false);
  if (!declared.is_array() || declared.empty()) {
    Invalid("the current version declares no egress");
  }
  if (Text(operation, "packageSha256", 64) != version.package_sha256) {
    Invalid("the grant names another package than the current version");
  }
  if (Field(operation, "egress") != declared) {
    Invalid("the grant templates are not the declared egress of the current version");
  }
  const auto expires_ms = Integer(operation, "expiresAtEpochMs");
  if (expires_ms <= NowEpochMs() || expires_ms <= created_ms ||
      expires_ms > created_ms + kMaxGrantMs) {
    Invalid("the grant expiry is not in its allowed window");
  }
  const auto grant_id = naim::ComputeSha256Hex(json::array({issuer, nonce}).dump());
  // A stored grant is not added again: a revoked grant stays revoked.
  std::vector<naim::SkillEgressGrantRecord> superseded;
  for (const auto &stored : store.LoadSkillEgressGrants(plane_name, skill_id)) {
    if (stored.grant_id == grant_id) Invalid("the grant is already stored");
    // A new grant replaces only the grants of its own owner.
    if (stored.owner_principal == owner && stored.package_sha256 == version.package_sha256 &&
        stored.revoked_at.empty() && stored.expires_at_ms > NowEpochMs()) {
      superseded.push_back(stored);
    }
  }
  naim::SkillEgressGrantRecord grant;
  grant.plane_name = plane_name;
  grant.skill_id = skill_id;
  grant.package_sha256 = version.package_sha256;
  grant.grant_id = grant_id;
  grant.authorization_json = json{{"meshApproval", proof}}.dump();
  grant.egress_json = declared.dump();
  grant.issuer_device_id = issuer;
  grant.issuer_principal = issuer_principal;
  grant.owner_principal = owner;
  grant.expires_at_ms = expires_ms;
  store.InsertSkillEgressGrant(grant);
  // The replaced grants are also cancelled in the broker. A failed broker
  // call leaves them revoked in the controller, which no longer sends them.
  for (const auto &old : superseded) {
    std::string error_code;
    (void)RevokeInBroker(db_path, plane_name, old.authorization_json, old.expires_at_ms,
                         &error_code);
  }
  // A grant of an earlier package of any owner ends with the new grant.
  RevokeOldPackages(db_path, plane_name);
  for (const auto &stored : store.LoadSkillEgressGrants(plane_name, skill_id)) {
    if (stored.grant_id == grant.grant_id) return GrantJson(stored, NowEpochMs());
  }
  throw std::runtime_error("the grant was not stored");
}

json PlaneSkillEgressGrantService::Revoke(const std::string &db_path,
                                          const std::string &plane_name,
                                          const std::string &skill_id,
                                          const std::string &grant_id,
                                          const std::string &owner) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  std::optional<naim::SkillEgressGrantRecord> grant;
  for (auto &stored : store.LoadSkillEgressGrants(plane_name, skill_id)) {
    if (stored.grant_id == grant_id) grant = std::move(stored);
  }
  if (!grant.has_value()) {
    throw PlaneSkillCatalogService::NotFound("grant '" + grant_id + "' not found");
  }
  if (owner.empty() || grant->owner_principal != owner) {
    throw Forbidden("the grant cannot be revoked with this credential");
  }
  const bool revoked = store.RevokeSkillEgressGrant(plane_name, skill_id, grant_id);
  // The broker keeps a revocation until the grant expires. A grant that was
  // already revoked here is revoked in the broker again: the call is safe to
  // repeat after a failed broker call. broker_revoked false: repeat it.
  std::string error_code;
  const bool broker_revoked = grant->expires_at_ms <= NowEpochMs() ||
                              RevokeInBroker(db_path, plane_name, grant->authorization_json,
                                             grant->expires_at_ms, &error_code);
  return json{{"grant_id", grant_id},
              {"revoked", true},
              {"was_active", revoked},
              {"broker_revoked", broker_revoked},
              {"broker_error", error_code}};
}

void PlaneSkillEgressGrantService::RevokeSkill(const std::string &db_path,
                                               const std::string &plane_name,
                                               const std::string &skill_id) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  for (const auto &grant : store.LoadSkillEgressGrants(plane_name, skill_id)) {
    if (!grant.revoked_at.empty() || grant.expires_at_ms <= NowEpochMs()) continue;
    store.RevokeSkillEgressGrant(plane_name, skill_id, grant.grant_id);
    std::string error_code;
    (void)RevokeInBroker(db_path, plane_name, grant.authorization_json, grant.expires_at_ms,
                         &error_code);
  }
}

void PlaneSkillEgressGrantService::RevokeOldPackages(const std::string &db_path,
                                                     const std::string &plane_name) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto desired_state = store.LoadDesiredState(plane_name);
  if (!desired_state.has_value() || !desired_state->skills.has_value()) return;
  for (const auto &skill_id : desired_state->skills->factory_skill_ids) {
    const auto records = store.LoadPlaneSkillCatalog(plane_name, {skill_id});
    // A skill with no current version keeps no grant.
    const std::string current =
        !records.empty() && records.front().current.has_value()
            ? records.front().current->package_sha256
            : std::string{};
    for (const auto &grant : store.LoadSkillEgressGrants(plane_name, skill_id)) {
      if (!grant.revoked_at.empty() || grant.expires_at_ms <= NowEpochMs() ||
          grant.package_sha256 == current) {
        continue;
      }
      store.RevokeSkillEgressGrant(plane_name, skill_id, grant.grant_id);
      std::string error_code;
      (void)RevokeInBroker(db_path, plane_name, grant.authorization_json, grant.expires_at_ms,
                           &error_code);
    }
  }
}

json PlaneSkillEgressGrantService::ReadAuthorization(const std::string &authorization_json,
                                                    const std::string &skill_id,
                                                    const std::string &package_sha256) const {
  const auto stored = json::parse(authorization_json, nullptr, false);
  if (!stored.is_object() || stored.size() != 1 || !stored.contains("meshApproval") ||
      !stored.at("meshApproval").is_object()) {
    return nullptr;
  }
  return json{{"skillGrant", stored}, {"skillId", skill_id}, {"packageSha256", package_sha256}};
}

bool PlaneSkillEgressGrantService::RevokeInBroker(const std::string &db_path,
                                                  const std::string &plane_name,
                                                  const std::string &authorization_json,
                                                  std::int64_t expires_at_ms,
                                                  std::string *error_code) const {
  if (expires_at_ms <= NowEpochMs()) return true;
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto desired_state = store.LoadDesiredState(plane_name);
  const PlaneBrowsingService browsing(nodes_);
  if (!desired_state.has_value() || !browsing.IsEnabled(*desired_state)) {
    *error_code = "browsing_disabled";
    return false;
  }
  const auto authorization = json::parse(authorization_json, nullptr, false);
  std::string error_message;
  const auto response = browsing.ProxyPlaneBrowsingRequest(
      db_path, *desired_state, "POST", "/revoke",
      json{{"egress_authorization", authorization}}.dump(), error_code, &error_message,
      kRevokeTimeoutMs);
  const bool revoked = response.has_value() && response->AsAnswer().status_code == 200;
  if (response.has_value() && !revoked) *error_code = "broker_revoke_failed";
  return revoked;
}

} // namespace naim::controller

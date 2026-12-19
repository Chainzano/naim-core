#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/settings/controller_node_names.h"

namespace naim::controller {

// The device grants for the declared public reads of the program skills of a
// plane. A grant is a device-signed release with one operation
// {kind: skill.egress_grant, skillId, packageSha256, egress, expiresAtEpochMs,
// ratePerHour}. The controller checks that the grant names the current
// package and its egress templates; the outbound broker checks the signature
// and each URL at read time.
// `owner` is the controller principal of the request ("user:<id>" or
// "service:<id>"): the HTTP service takes it from the plane credential.
class PlaneSkillEgressGrantService final {
public:
  explicit PlaneSkillEgressGrantService(const ControllerNodeNames& nodes) : nodes_(nodes) {}

  // A grant of another owner.
  class Forbidden final : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
  };

  // {"grants": [grant]} of this owner, newest first, also revoked and
  // expired grants.
  nlohmann::json List(const std::string &db_path, const std::string &plane_name,
                      const std::string &skill_id, const std::string &owner) const;
  // Stores {"meshApproval": <signed envelope>} as the active grant of the
  // current package. An earlier active grant of that package and owner is
  // revoked.
  nlohmann::json Add(const std::string &db_path, const std::string &plane_name,
                     const std::string &skill_id, const nlohmann::json &payload,
                     const std::string &owner) const;
  // Revokes a grant of this owner in the controller and in the outbound
  // broker. Throws Forbidden for a grant of another owner.
  nlohmann::json Revoke(const std::string &db_path, const std::string &plane_name,
                        const std::string &skill_id, const std::string &grant_id,
                        const std::string &owner) const;

  // Revokes the active grants of the skills of the plane that name another
  // package than the current version, in the controller and in the outbound
  // broker. A grant allows one package: after a new or a revoked version an
  // old grant cannot run and must not stay active out of the owner's view.
  void RevokeOldPackages(const std::string &db_path, const std::string &plane_name) const;

  // The egress_authorization of one public read with the stored grant
  // {"meshApproval": <signed envelope>}: {skillGrant: <the stored grant>,
  // skillId, packageSha256}. The outbound broker checks the signed envelope.
  // Null for a stored grant without its envelope.
  nlohmann::json ReadAuthorization(const std::string &authorization_json,
                                   const std::string &skill_id,
                                   const std::string &package_sha256) const;

  // Revokes every active grant of the skill on the plane, in the controller
  // and in the outbound broker (before a skill delete). A failed broker call
  // does not stop the delete: the controller no longer sends the grant.
  void RevokeSkill(const std::string &db_path, const std::string &plane_name,
                   const std::string &skill_id) const;

private:
  // Cancels a grant in the outbound broker; returns false when the plane has
  // no browsing or the broker did not confirm. `error_code` names the cause.
  bool RevokeInBroker(const std::string &db_path, const std::string &plane_name,
                      const std::string &authorization_json, std::int64_t expires_at_ms,
                      std::string *error_code) const;

  const ControllerNodeNames& nodes_;
};

} // namespace naim::controller

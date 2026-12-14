#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// The device grants for the declared public reads of the program skills of a
// plane. A grant is a device-signed release with one operation
// {kind: skill.egress_grant, skillId, packageSha256, egress, expiresAtEpochMs,
// ratePerHour}. The controller checks that the grant names the current
// package and its egress templates; the outbound broker checks the signature
// and each URL at read time.
class PlaneSkillEgressGrantService final {
public:
  // {"grants": [grant]}, newest first, also revoked and expired grants.
  nlohmann::json List(const std::string &db_path, const std::string &plane_name,
                      const std::string &skill_id) const;
  // Stores {"meshApproval": <signed envelope>} as the active grant of the
  // current package. An earlier active grant of that package is revoked.
  nlohmann::json Add(const std::string &db_path, const std::string &plane_name,
                     const std::string &skill_id, const nlohmann::json &payload) const;
  // Revokes the grant in the controller and in the outbound broker.
  nlohmann::json Revoke(const std::string &db_path, const std::string &plane_name,
                        const std::string &skill_id, const std::string &grant_id) const;

private:
  // Cancels a grant in the outbound broker; returns false when the plane has
  // no browsing or the broker did not confirm. `error_code` names the cause.
  bool RevokeInBroker(const std::string &db_path, const std::string &plane_name,
                      const std::string &authorization_json, std::int64_t expires_at_ms,
                      std::string *error_code) const;
};

} // namespace naim::controller

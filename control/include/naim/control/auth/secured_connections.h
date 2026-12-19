#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "naim/control/infra/service_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The users of secured connections: a name and a public SSH key. They sign in
// only to the planes that name them, and they are not users of the controller.
class SecuredConnections final {
 public:
  using User = naim::SecuredConnectionUserRecord;

  explicit SecuredConnections(naim::ControllerStore& store);

  nlohmann::json List(const std::optional<std::string>& search, bool include_revoked) const;
  // The log of the sign-ins.
  nlohmann::json Log(const std::optional<std::string>& plane_name,
                     const std::optional<std::string>& user_id, int limit) const;
  // Throws if the text is not a public SSH key.
  ServiceResult Create(const nlohmann::json& body);
  // Changes the fields that the body has.
  ServiceResult Change(User user, const nlohmann::json& body);
  ServiceResult Revoke(const User& user);

 private:
  static nlohmann::json Payload(const User& user);
  // Gives the stored user, or a refusal for a user without a name or a key.
  ServiceResult Save(User user, ServiceOutcome done);

  naim::ControllerStore& store_;
};

}  // namespace naim::controller

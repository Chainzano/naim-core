#include "naim/control/auth/secured_connections.h"

#include <utility>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/infra/nullable_json.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using composition_support::Trim;
using nlohmann::json;

namespace {

json LogPayload(const naim::SecuredConnectionAuthLogRecord& log) {
  auto payload = json::parse(log.payload_json.empty() ? "{}" : log.payload_json, nullptr, false);
  if (payload.is_discarded()) {
    payload = json::object();
  }
  return json{{"id", log.id},
              {"plane_name", log.plane_name},
              {"user_id", log.user_id},
              {"user_name", log.user_name},
              {"fingerprint", log.fingerprint},
              {"event_type", log.event_type},
              {"outcome", log.outcome},
              {"remote_addr", log.remote_addr},
              {"message", log.message},
              {"created_at", log.created_at},
              {"payload", std::move(payload)}};
}

ServiceResult RefuseIncomplete() {
  return ServiceResult::Refused(ServiceOutcome::InvalidRequest, "bad_request",
                                "name and public_key are required");
}

}  // namespace

SecuredConnections::SecuredConnections(naim::ControllerStore& store) : store_(store) {}

json SecuredConnections::List(const std::optional<std::string>& search,
                              bool include_revoked) const {
  auto items = json::array();
  for (const auto& user : store_.LoadSecuredConnectionUsers(search, include_revoked)) {
    items.push_back(Payload(user));
  }
  return items;
}

json SecuredConnections::Log(const std::optional<std::string>& plane_name,
                             const std::optional<std::string>& user_id, int limit) const {
  auto items = json::array();
  for (const auto& log : store_.LoadSecuredConnectionAuthLog(plane_name, user_id, limit)) {
    items.push_back(LogPayload(log));
  }
  return items;
}

ServiceResult SecuredConnections::Create(const json& body) {
  User user;
  user.id = "scu_" + AuthSupportService().SanitizeTokenForPath(naim::RandomTokenBase64(18));
  user.name = Trim(body.value("name", std::string{}));
  user.public_key = Trim(body.value("public_key", std::string{}));
  if (user.name.empty() || user.public_key.empty()) {
    return RefuseIncomplete();
  }
  user.fingerprint = AuthSupportService().ComputeSshPublicKeyFingerprint(user.public_key);
  return Save(std::move(user), ServiceOutcome::Created);
}

ServiceResult SecuredConnections::Change(User user, const json& body) {
  if (body.contains("name")) {
    user.name = Trim(body.value("name", std::string{}));
  }
  if (body.contains("public_key")) {
    user.public_key = Trim(body.value("public_key", std::string{}));
    user.fingerprint = AuthSupportService().ComputeSshPublicKeyFingerprint(user.public_key);
  }
  return Save(std::move(user), ServiceOutcome::Ok);
}

ServiceResult SecuredConnections::Revoke(const User& user) {
  store_.RevokeSecuredConnectionUser(user.id, ControllerTimeSupport::UtcNowSqlTimestamp());
  return ServiceResult{ServiceOutcome::Ok, json{{"status", "revoked"}}};
}

ServiceResult SecuredConnections::Save(User user, ServiceOutcome done) {
  if (user.name.empty() || user.public_key.empty()) {
    return RefuseIncomplete();
  }
  user.search_text = user.id + " " + user.name + " " + user.public_key + " " + user.fingerprint +
                     " " + user.last_authorized_at + " " + user.created_at + " " + user.updated_at;
  store_.UpsertSecuredConnectionUser(user);
  return ServiceResult{
      done,
      json{{"item", Payload(store_.LoadActiveSecuredConnectionUser(user.id).value_or(user))}}};
}

json SecuredConnections::Payload(const User& user) {
  return json{{"id", user.id},
              {"name", user.name},
              {"public_key", user.public_key},
              {"fingerprint", user.fingerprint},
              {"last_authorized_at", NullableJson::Text(user.last_authorized_at)},
              {"created_at", user.created_at},
              {"updated_at", user.updated_at},
              {"revoked_at", NullableJson::Text(user.revoked_at)}};
}

}  // namespace naim::controller

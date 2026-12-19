#pragma once

#include <expected>
#include <nlohmann/json.hpp>
#include <string>

#include "naim/control/auth/audit_actor.h"
#include "naim/control/auth/login_link_redeem_limiter.h"
#include "naim/control/infra/service_result.h"
#include "naim/control/settings/public_links.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Login links. A user makes a link to the own account. A person who opens the
// link gets a browser session of that account without a passkey. The session
// ends no later than the link. The end of the link ends its sessions.
class LoginLinks final {
 public:
  static constexpr int kMinHours = 1;
  static constexpr int kMaxHours = 168;
  static constexpr int kDefaultHours = 24;
  static constexpr int kMaxUses = 100;

  // Who opens a link.
  struct Visitor {
    std::string address;
    std::string user_agent;
  };
  struct Login {
    std::string session_token;
    // The user and the link.
    nlohmann::json payload;
  };

  // The limiter counts the failed attempts for all requests of the process.
  LoginLinks(naim::ControllerStore& store, LoginLinkRedeemLimiter& limiter,
             const PublicLinks& links);

  // The login link part of a session, or null for other sessions.
  static nlohmann::json SessionPayload(const naim::UserRecord& user,
                                       const naim::AuthSessionRecord& session);

  // The links of the user, without a token.
  nlohmann::json List(int user_id) const;
  // Throws std::invalid_argument if a field of the body is wrong. The token is
  // in this result only.
  ServiceResult Create(const nlohmann::json& body, const AuditActor& actor);
  ServiceResult Revoke(int link_id, const AuditActor& actor);
  // false: this address had too many failed attempts.
  bool Accepts(const std::string& address) const;
  // One answer for each failure. The audit log has the reason, not the token.
  std::expected<Login, ServiceResult> Open(const std::string& token, const Visitor& visitor);

 private:
  static bool IsToken(const std::string& text);
  static int IntegerField(const nlohmann::json& body, const char* key, int fallback, int min_value,
                          int max_value);
  static std::string LabelField(const nlohmann::json& body);
  static nlohmann::json LinkPayload(const naim::LoginLinkRecord& link, int active_sessions);
  std::unexpected<ServiceResult> Fail(const std::string& reason, int link_id,
                                      const Visitor& visitor);
  void Audit(const std::string& event, const std::string& outcome, const AuditActor& actor,
             int link_id, const nlohmann::json& detail);

  naim::ControllerStore& store_;
  LoginLinkRedeemLimiter& limiter_;
  const PublicLinks& links_;
};

}  // namespace naim::controller

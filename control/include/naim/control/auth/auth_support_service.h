#pragma once

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_pending_flows.h"
#include "naim/control/auth/login_link_redeem_limiter.h"
#include "naim/http/controller_http_types.h"

#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

class AuthSupportService {
public:
  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  AuthenticateControllerUserSession(
      naim::ControllerStore &store, const HttpRequest &request,
      const std::optional<std::string> &session_kind =
          std::optional<std::string>("web")) const;

  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  AuthenticateControllerServiceAccount(naim::ControllerStore &store,
                                       const HttpRequest &request,
                                       const std::string &required_scope) const;

  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  AuthenticatePlaneServiceAccount(naim::ControllerStore& store,
                                  const HttpRequest& request,
                                  const std::string& plane_name,
                                  const std::string& required_scope) const;

  std::optional<naim::UserRecord>
  RequireControllerAdminUser(naim::ControllerStore &store,
                             const HttpRequest &request) const;

  // True when the request carries an active access key. The router uses it
  // to answer 403 instead of 401 when the key does not have the scope.
  bool HasActiveAccessKey(naim::ControllerStore &store,
                          const HttpRequest &request) const;

  // Ends the session that the request carries. Service account tokens are
  // not sessions and stay valid.
  void RevokeControllerSession(naim::ControllerStore &store,
                               const HttpRequest &request) const;

  std::string ResolveWebAuthnRpId(const HttpRequest &request) const;
  std::string ResolveWebAuthnOrigin(const HttpRequest &request) const;
  std::string ResolveWebAuthnRpName() const;
  std::string ResolvePublicBasePath() const;
  std::string BuildPublicPath(const std::string &path) const;
  std::string BuildRegistrationUrl(const HttpRequest &request,
                                   const std::string &token) const;
  nlohmann::json RunWebAuthnHelper(const std::string &action,
                                   const nlohmann::json &payload) const;
  std::string SessionCookieHeader(const std::string &token,
                                  const HttpRequest &request) const;
  std::string ClearSessionCookieHeader(const HttpRequest &request) const;
  bool IsSecureRequestTransport(const HttpRequest &request) const;
  std::string ResolveRequestRemoteAddress(const HttpRequest &request) const;
  // Returns the session token. The store keeps only its SHA-256 hash.
  std::string CreateControllerSession(
      naim::ControllerStore &store, int user_id,
      const std::string &session_kind, const std::string &plane_name = "",
      const std::optional<std::string> &expires_at = std::nullopt) const;
  std::string BuildSshChallengeMessage(const std::string &username,
                                       const std::string &plane_name,
                                       const std::string &challenge_token,
                                       const std::string &expires_at) const;
  std::string SanitizeTokenForPath(const std::string &value) const;
  std::string
  ComputeSshPublicKeyFingerprint(const std::string &public_key) const;
  bool VerifySshDetachedSignature(const std::string &username,
                                  const std::string &public_key,
                                  const std::string &message,
                                  const std::string &signature) const;

  std::optional<PendingWebAuthnFlow>
  LoadPendingWebAuthnFlow(const std::string &flow_id) const;
  void SavePendingWebAuthnFlow(const PendingWebAuthnFlow &flow) const;
  void ErasePendingWebAuthnFlow(const std::string &flow_id) const;

  std::optional<PendingSshChallenge>
  LoadPendingSshChallenge(const std::string &challenge_id) const;
  void SavePendingSshChallenge(const PendingSshChallenge &challenge) const;
  void ErasePendingSshChallenge(const std::string &challenge_id) const;

  void CleanupExpiredPendingAuthFlows() const;

  // Counts the failed login link attempts of each address.
  LoginLinkRedeemLimiter &LoginLinkLimiter() const;

  // Every plane API call needs a credential: a browser session, an access key
  // with plane:access (bound to this plane or unbound), or a plane-bound
  // service, SSH or secured-connection session.
  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  AuthenticatePlaneRequest(naim::ControllerStore &store,
                           const HttpRequest &request,
                           const std::string &plane_name) const;

  // The office service of the plane sends the request with the plane runtime
  // token (POST /api/v1/planes/<plane>/reflection). No other credential is
  // accepted on that route.
  bool AuthenticatePlaneOffice(naim::ControllerStore &store,
                               const HttpRequest &request,
                               const std::string &plane_name) const;

private:
  mutable std::mutex pending_webauthn_mutex_;
  mutable std::map<std::string, PendingWebAuthnFlow> pending_webauthn_flows_;
  mutable std::mutex pending_ssh_mutex_;
  mutable std::map<std::string, PendingSshChallenge> pending_ssh_challenges_;
  mutable LoginLinkRedeemLimiter login_link_limiter_{
      naim::controller::kLoginLinkMaxFailedAttempts,
      std::chrono::seconds(naim::controller::kLoginLinkFailureWindowSeconds),
      naim::controller::kLoginLinkMaxTrackedAddresses};
};

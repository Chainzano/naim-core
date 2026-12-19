#pragma once

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/auth/auth_pending_flows.h"
#include "naim/control/auth/login_link_redeem_limiter.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

class AuthSupportService {
public:
  // The person who signed in, in the browser or with naim-cli, or the owner of
  // an MCP key. A session that belongs to one plane is not accepted.
  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  AuthenticateControllerUserSession(
      naim::ControllerStore &store,
      const naim::controller::AuthCredentials &credentials) const;

  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  AuthenticateControllerServiceAccount(naim::ControllerStore &store,
                                       const naim::controller::AuthCredentials &credentials,
                                       const std::string &required_scope) const;

  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  AuthenticatePlaneServiceAccount(naim::ControllerStore& store,
                                  const naim::controller::AuthCredentials& credentials,
                                  const std::string& plane_name,
                                  const std::string& required_scope) const;

  std::optional<naim::UserRecord>
  RequireControllerAdminUser(naim::ControllerStore &store,
                             const naim::controller::AuthCredentials &credentials) const;

  // True when the request carries an active access key. The router uses it
  // to answer 403 instead of 401 when the key does not have the scope.
  bool HasActiveAccessKey(naim::ControllerStore &store,
                          const naim::controller::AuthCredentials &credentials) const;

  // Ends the session that the request carries. Service account tokens are
  // not sessions and stay valid.
  void RevokeControllerSession(naim::ControllerStore &store,
                               const naim::controller::AuthCredentials &credentials) const;

  std::string ResolveWebAuthnRpName() const;
  std::string ResolvePublicBasePath() const;
  nlohmann::json RunWebAuthnHelper(const std::string &action,
                                   const nlohmann::json &payload) const;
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
                                  const std::string &signature,
                                  const std::string &signature_namespace) const;

  std::optional<naim::controller::PendingWebAuthnFlow>
  LoadPendingWebAuthnFlow(const std::string &flow_id) const;
  void SavePendingWebAuthnFlow(const naim::controller::PendingWebAuthnFlow &flow) const;
  void ErasePendingWebAuthnFlow(const std::string &flow_id) const;

  std::optional<naim::controller::PendingSshChallenge>
  LoadPendingSshChallenge(const std::string &challenge_id) const;
  void SavePendingSshChallenge(const naim::controller::PendingSshChallenge &challenge) const;
  void ErasePendingSshChallenge(const std::string &challenge_id) const;
  // Gives a challenge for a session of naim-cli and erases it, so only one
  // caller gets it.
  std::optional<naim::controller::PendingSshChallenge>
  TakePendingCliChallenge(const std::string &challenge_id) const;

  void CleanupExpiredPendingAuthFlows() const;

  // Counts the failed login link attempts of each address.
  naim::controller::LoginLinkRedeemLimiter &LoginLinkLimiter() const;

  // Every plane API call needs a credential: a browser session, an access key
  // with plane:access (bound to this plane or unbound), or a plane-bound
  // service, SSH or secured-connection session.
  std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
  AuthenticatePlaneRequest(naim::ControllerStore &store,
                           const naim::controller::AuthCredentials &credentials,
                           const std::string &plane_name) const;

  // The office service of the plane sends the request with the plane runtime
  // token (POST /api/v1/planes/<plane>/reflection). No other credential is
  // accepted on that route.
  bool AuthenticatePlaneOffice(naim::ControllerStore &store,
                               const naim::controller::AuthCredentials &credentials,
                               const std::string &plane_name) const;

private:
  mutable std::mutex pending_webauthn_mutex_;
  mutable std::map<std::string, naim::controller::PendingWebAuthnFlow> pending_webauthn_flows_;
  mutable std::mutex pending_ssh_mutex_;
  mutable std::map<std::string, naim::controller::PendingSshChallenge> pending_ssh_challenges_;
  mutable naim::controller::LoginLinkRedeemLimiter login_link_limiter_{
      naim::controller::kLoginLinkMaxFailedAttempts,
      std::chrono::seconds(naim::controller::kLoginLinkFailureWindowSeconds),
      naim::controller::kLoginLinkMaxTrackedAddresses};
};

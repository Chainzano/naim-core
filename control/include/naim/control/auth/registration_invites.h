#pragma once

#include <expected>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/control/settings/public_links.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The invites for a new account, and for the recovery of an account. The token
// is safe in a URL path. The database keeps only its hash.
class RegistrationInvites final {
 public:
  static constexpr int kLifetimeSeconds = 60 * 60;

  struct NewInvite {
    naim::RegistrationInviteRecord record;
    std::string token;
  };
  // The account that an invite permits.
  struct Account {
    std::string token_hash;
    std::string username;
    // 0 for a new user, otherwise the local account to recover.
    int recovered_user_id = 0;
  };

  RegistrationInvites(naim::ControllerStore& store, const PublicLinks& links);

  // recovered_user_id: the invite is for the recovery of this user.
  NewInvite Create(int creator_user_id, int lifetime_seconds = kLifetimeSeconds,
                   int recovered_user_id = 0);
  // The invite with its token and its page in the Web UI.
  nlohmann::json Payload(const NewInvite& invite) const;
  // The invites that can be used. They have no token.
  nlohmann::json List() const;
  // The invite of a token that can be used, with the name of a recovered user.
  std::optional<nlohmann::json> Read(const std::string& token) const;

  ServiceResult Revoke(int id);

  // The account for a token, or the refusal. A recovery invite ignores the name.
  std::expected<Account, ServiceResult> Open(const std::string& token,
                                             const std::string& username) const;
  // Consume the invite and enroll the verified credential in one transaction.
  std::optional<naim::UserRecord> Accept(const Account& account,
                                          naim::InvitedCredential credential) const;

 private:
  std::optional<naim::RegistrationInviteRecord> FindUsable(const std::string& token_hash) const;

  naim::ControllerStore& store_;
  const PublicLinks& links_;
};

}  // namespace naim::controller

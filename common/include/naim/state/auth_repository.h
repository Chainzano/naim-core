#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <sqlite3.h>

#include "naim/state/sqlite_store.h"

namespace naim {

class AuthRepository final {
public:
  explicit AuthRepository(sqlite3 *db);

  int LoadUserCount() const;
  std::optional<UserRecord> LoadUserById(int user_id) const;
  std::optional<UserRecord>
  LoadUserByUsername(const std::string &username) const;
  std::vector<UserRecord> LoadUsers() const;

  UserRecord CreateBootstrapAdmin(const std::string &username);
  UserRecord CreateInvitedUser(const std::string &invite_token_hash,
                               const std::string &username);

  void UpdateUserLastLoginAt(int user_id, const std::string &last_login_at);
  bool SetTrainingOperator(int user_id, bool enabled);
  // Changes the role and the disabled flag in one transaction. The last
  // active administrator cannot lose the role or be disabled. Disabling a
  // user revokes the browser and SSH sessions of that user.
  UserAccessUpdateResult UpdateUserAccess(int user_id, const std::string &role,
                                          bool disabled,
                                          const std::string &changed_at);

  void InsertWebAuthnCredential(const WebAuthnCredentialRecord &credential);
  void UpdateWebAuthnCredentialCounter(const std::string &credential_id,
                                       std::uint32_t counter,
                                       const std::string &last_used_at);
  std::vector<WebAuthnCredentialRecord>
  LoadWebAuthnCredentialsForUser(int user_id) const;
  std::optional<WebAuthnCredentialRecord>
  LoadWebAuthnCredentialById(const std::string &credential_id) const;
  bool DeleteWebAuthnCredential(int user_id, int credential_row_id);

  RegistrationInviteRecord
  CreateRegistrationInvite(int created_by_user_id,
                           const std::string &token_hash,
                           const std::string &expires_at, int target_user_id);
  std::optional<RegistrationInviteRecord>
  LoadRegistrationInviteByTokenHash(const std::string &token_hash) const;
  std::vector<RegistrationInviteRecord> LoadActiveRegistrationInvites() const;
  bool MarkRegistrationInviteUsed(const std::string &token_hash,
                                  int used_by_user_id,
                                  const std::string &used_at);
  bool RevokeRegistrationInvite(int invite_id, const std::string &revoked_at);

  void InsertUserSshKey(const UserSshKeyRecord &ssh_key);
  std::vector<UserSshKeyRecord> LoadActiveUserSshKeys(int user_id) const;
  std::optional<UserSshKeyRecord>
  LoadActiveUserSshKeyByFingerprint(int user_id,
                                    const std::string &fingerprint) const;
  std::optional<UserSshKeyRecord>
  LoadActiveUserSshKeyById(int ssh_key_id) const;
  bool RevokeUserSshKey(int ssh_key_id, const std::string &revoked_at);
  void TouchUserSshKey(int ssh_key_id, const std::string &last_used_at);

  void InsertAuthSession(const AuthSessionRecord &session);
  std::optional<AuthSessionRecord>
  LoadActiveAuthSession(const std::string &token_hash,
                        const std::optional<std::string> &session_kind,
                        const std::optional<std::string> &plane_name) const;
  std::vector<AuthSessionRecord> LoadActiveAuthSessionsForUser(int user_id) const;
  bool RevokeAuthSession(const std::string &token_hash,
                         const std::string &revoked_at);
  int RevokeAuthSessionsForUser(int user_id, const std::string &revoked_at);
  int RevokeCliSessionsForUser(int user_id, const std::string &revoked_at);
  bool TouchAuthSession(const std::string &token_hash,
                        const std::string &last_used_at);
  LoginLinkRecord InsertLoginLink(const LoginLinkRecord &link);
  // The links of the user that are not revoked and not expired, newest first.
  std::vector<LoginLinkRecord> LoadLoginLinksForUser(int user_id) const;
  std::optional<LoginLinkRecord> LoadLoginLinkById(int link_id) const;
  // Counts one use of an active link that has uses left. Returns the link
  // after the use, or nothing when the link is unknown, revoked, expired or
  // used up.
  std::optional<LoginLinkRecord> UseLoginLink(const std::string &token_hash,
                                              const std::string &used_at,
                                              const std::string &used_ip);
  // Revokes a link of the user and the sessions that the link opened.
  // Returns the number of revoked sessions, or nothing when the user has no
  // such link that is not revoked.
  std::optional<int> RevokeLoginLink(int user_id, int link_id,
                                     const std::string &revoked_at);
  void InsertServiceAccount(const ServiceAccountRecord &account);
  void UpsertServiceAccount(const ServiceAccountRecord &account);
  std::vector<ServiceAccountRecord>
  LoadServiceAccounts(bool include_revoked) const;
  std::optional<ServiceAccountRecord>
  LoadActiveServiceAccountByTokenHash(const std::string &token_hash) const;
  std::optional<ServiceAccountRecord>
  LoadServiceAccountById(const std::string &id) const;
  std::optional<ServiceAccountRecord>
  LoadServiceAccountByName(const std::string &name) const;
  bool RotateServiceAccount(const std::string &id,
                            const std::string &token_hash,
                            const std::string &rotated_at);
  bool RevokeServiceAccount(const std::string &id,
                            const std::string &revoked_at);
  bool TouchServiceAccount(const std::string &id,
                           const std::string &last_used_at);
  void InsertInstallationGrant(const InstallationGrantRecord &grant);
  std::optional<InstallationGrantRecord>
  LoadActiveInstallationGrantByTokenHash(const std::string &token_hash) const;
  std::optional<InstallationGrantRecord>
  LoadInstallationGrantById(const std::string &id) const;
  std::vector<InstallationGrantRecord>
  LoadInstallationGrants(bool include_terminal) const;
  // Call it in a transaction, and do not commit that when the result is false.
  bool CompleteInstallationGrantExchange(
      const std::string &id, const std::string &exchange_id,
      const std::string &response_envelope_json,
      const std::string &receipt_hash, const std::string &exchanged_at,
      const std::vector<ServiceAccountRecord> &accounts);
  bool AcknowledgeInstallationGrant(const std::string &id,
                                    const std::string &receipt_hash,
                                    const std::string &acknowledged_at);
  bool RevokeInstallationGrant(const std::string &id,
                               const std::string &revoked_at);
  void InsertAuthAuditEvent(const AuthAuditEventRecord &event);
  std::vector<AuthAuditEventRecord>
  LoadAuthAuditEvents(const std::optional<std::string> &grant_id,
                      int limit) const;

  void UpsertSecuredConnectionUser(const SecuredConnectionUserRecord &user);
  std::optional<SecuredConnectionUserRecord>
  LoadActiveSecuredConnectionUser(const std::string &user_id) const;
  std::optional<SecuredConnectionUserRecord>
  LoadActiveSecuredConnectionUserByNameAndFingerprint(
      const std::string &name, const std::string &fingerprint) const;
  std::optional<SecuredConnectionUserRecord>
  LoadActiveSecuredConnectionUserByFingerprint(
      const std::string &fingerprint) const;
  std::vector<SecuredConnectionUserRecord>
  LoadSecuredConnectionUsers(const std::optional<std::string> &search,
                             bool include_revoked) const;
  bool RevokeSecuredConnectionUser(const std::string &user_id,
                                   const std::string &revoked_at);
  void TouchSecuredConnectionUser(const std::string &user_id,
                                  const std::string &last_authorized_at);
  void
  InsertSecuredConnectionSession(const SecuredConnectionSessionRecord &session);
  std::optional<SecuredConnectionSessionRecord>
  LoadActiveSecuredConnectionSession(const std::string &token_hash,
                                     const std::string &plane_name) const;
  bool TouchSecuredConnectionSession(const std::string &token_hash,
                                     const std::string &last_used_at);
  void
  InsertSecuredConnectionAuthLog(const SecuredConnectionAuthLogRecord &log);
  std::vector<SecuredConnectionAuthLogRecord>
  LoadSecuredConnectionAuthLog(const std::optional<std::string> &plane_name,
                               const std::optional<std::string> &user_id,
                               int limit) const;

private:
  static UserRecord ReadUser(sqlite3_stmt *statement);
  static WebAuthnCredentialRecord
  ReadWebAuthnCredential(sqlite3_stmt *statement);
  static RegistrationInviteRecord
  ReadRegistrationInvite(sqlite3_stmt *statement);
  static UserSshKeyRecord ReadUserSshKey(sqlite3_stmt *statement);
  static AuthSessionRecord ReadAuthSession(sqlite3_stmt *statement);
  static LoginLinkRecord ReadLoginLink(sqlite3_stmt *statement);
  static ServiceAccountRecord ReadServiceAccount(sqlite3_stmt *statement);
  static InstallationGrantRecord
  ReadInstallationGrant(sqlite3_stmt *statement);
  static AuthAuditEventRecord ReadAuthAuditEvent(sqlite3_stmt *statement);
  static SecuredConnectionUserRecord
  ReadSecuredConnectionUser(sqlite3_stmt *statement);
  static SecuredConnectionSessionRecord
  ReadSecuredConnectionSession(sqlite3_stmt *statement);
  static SecuredConnectionAuthLogRecord
  ReadSecuredConnectionAuthLog(sqlite3_stmt *statement);

  sqlite3 *db_;
};

} // namespace naim

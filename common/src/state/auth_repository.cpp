#include "naim/state/auth_repository.h"

#include "naim/state/sqlite_statement.h"

#include <algorithm>
#include <stdexcept>

namespace naim {

namespace {

using Statement = SqliteStatement;

std::string ToColumnText(sqlite3_stmt *statement, int column_index) {
  const unsigned char *text = sqlite3_column_text(statement, column_index);
  if (text == nullptr) {
    return "";
  }
  return reinterpret_cast<const char *>(text);
}

std::optional<int> ToOptionalColumnInt(sqlite3_stmt *statement,
                                       int column_index) {
  if (sqlite3_column_type(statement, column_index) == SQLITE_NULL) {
    return std::nullopt;
  }
  return sqlite3_column_int(statement, column_index);
}

void Exec(sqlite3 *db, const std::string &sql) {
  char *error_message = nullptr;
  const int rc =
      sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error_message);
  if (rc != SQLITE_OK) {
    const std::string message =
        error_message == nullptr ? "unknown sqlite error" : error_message;
    sqlite3_free(error_message);
    throw std::runtime_error("sqlite exec failed: " + message);
  }
}

} // namespace

AuthRepository::AuthRepository(sqlite3 *db) : db_(db) {}

int AuthRepository::LoadUserCount() const {
  SqliteStatement statement(db_, "SELECT COUNT(*) FROM users;");
  if (!statement.StepRow()) {
    return 0;
  }
  return sqlite3_column_int(statement.raw(), 0);
}

std::optional<UserRecord> AuthRepository::LoadUserById(int user_id) const {
  SqliteStatement statement(db_, "SELECT id, username, role, created_at, "
                                 "updated_at, last_login_at, disabled "
                                 "FROM users WHERE id = ?1;");
  statement.BindInt(1, user_id);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadUser(statement.raw());
}

std::optional<UserRecord>
AuthRepository::LoadUserByUsername(const std::string &username) const {
  SqliteStatement statement(db_, "SELECT id, username, role, created_at, "
                                 "updated_at, last_login_at, disabled "
                                 "FROM users WHERE username = ?1;");
  statement.BindText(1, username);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadUser(statement.raw());
}

std::vector<UserRecord> AuthRepository::LoadUsers() const {
  SqliteStatement statement(db_, "SELECT id, username, role, created_at, "
                                 "updated_at, last_login_at, disabled "
                                 "FROM users ORDER BY id ASC;");
  std::vector<UserRecord> users;
  while (statement.StepRow()) {
    users.push_back(ReadUser(statement.raw()));
  }
  return users;
}

UserRecord AuthRepository::CreateBootstrapAdmin(const std::string &username) {
  Exec(db_, "BEGIN IMMEDIATE;");
  try {
    Statement count_statement(db_, "SELECT COUNT(*) FROM users;");
    if (!count_statement.StepRow()) {
      throw std::runtime_error("failed to count users");
    }
    if (sqlite3_column_int(count_statement.raw(), 0) != 0) {
      throw std::runtime_error(
          "bootstrap admin can be created only when user base is empty");
    }
    Statement insert_statement(
        db_, "INSERT INTO users(username, role, updated_at) "
             "VALUES (?1, 'admin', CURRENT_TIMESTAMP);");
    insert_statement.BindText(1, username);
    insert_statement.StepDone();
    const int user_id = static_cast<int>(sqlite3_last_insert_rowid(db_));
    Exec(db_, "COMMIT;");
    return *LoadUserById(user_id);
  } catch (...) {
    Exec(db_, "ROLLBACK;");
    throw;
  }
}

UserRecord
AuthRepository::CreateInvitedUser(const std::string &invite_token_hash,
                                  const std::string &username) {
  Exec(db_, "BEGIN IMMEDIATE;");
  try {
    Statement invite_statement(
        db_, "SELECT id FROM registration_invites "
             "WHERE token_hash = ?1 AND target_user_id = 0 "
             "AND revoked_at = '' AND used_at = '' "
             "AND expires_at >= CURRENT_TIMESTAMP;");
    invite_statement.BindText(1, invite_token_hash);
    if (!invite_statement.StepRow()) {
      throw std::runtime_error(
          "invite token is missing, expired, or already used");
    }
    const int invite_id = sqlite3_column_int(invite_statement.raw(), 0);
    Statement insert_statement(
        db_, "INSERT INTO users(username, role, updated_at) "
             "VALUES (?1, 'user', CURRENT_TIMESTAMP);");
    insert_statement.BindText(1, username);
    insert_statement.StepDone();
    const int user_id = static_cast<int>(sqlite3_last_insert_rowid(db_));
    Statement update_invite_statement(
        db_, "UPDATE registration_invites "
             "SET used_by_user_id = ?2, used_at = CURRENT_TIMESTAMP "
             "WHERE id = ?1;");
    update_invite_statement.BindInt(1, invite_id);
    update_invite_statement.BindInt(2, user_id);
    update_invite_statement.StepDone();
    Exec(db_, "COMMIT;");
    return *LoadUserById(user_id);
  } catch (...) {
    Exec(db_, "ROLLBACK;");
    throw;
  }
}

bool AuthRepository::SetTrainingOperator(int user_id, bool enabled) {
  Statement statement(db_, "UPDATE users SET role=?2, updated_at=CURRENT_TIMESTAMP "
                           "WHERE id=?1 AND role IN ('user','training_operator')");
  statement.BindInt(1, user_id);
  statement.BindText(2, enabled ? "training_operator" : "user");
  statement.StepDone();
  return sqlite3_changes(db_) == 1;
}

UserAccessUpdateResult
AuthRepository::UpdateUserAccess(int user_id, const std::string &role,
                                 bool disabled, const std::string &changed_at) {
  Exec(db_, "BEGIN IMMEDIATE;");
  try {
    const auto current = LoadUserById(user_id);
    if (!current.has_value()) {
      Exec(db_, "ROLLBACK;");
      return UserAccessUpdateResult::kNotFound;
    }
    const bool removes_admin = current->role == "admin" && !current->disabled &&
                               (role != "admin" || disabled);
    if (removes_admin) {
      Statement count(db_, "SELECT COUNT(*) FROM users "
                           "WHERE role = 'admin' AND disabled = 0;");
      if (!count.StepRow() || sqlite3_column_int(count.raw(), 0) <= 1) {
        Exec(db_, "ROLLBACK;");
        return UserAccessUpdateResult::kLastAdministrator;
      }
    }
    Statement update(db_, "UPDATE users SET role = ?2, disabled = ?3, "
                          "updated_at = CURRENT_TIMESTAMP WHERE id = ?1;");
    update.BindInt(1, user_id);
    update.BindText(2, role);
    update.BindInt(3, disabled ? 1 : 0);
    update.StepDone();
    if (disabled) {
      RevokeAuthSessionsForUser(user_id, changed_at);
    }
    Exec(db_, "COMMIT;");
    return UserAccessUpdateResult::kUpdated;
  } catch (...) {
    Exec(db_, "ROLLBACK;");
    throw;
  }
}

void AuthRepository::UpdateUserLastLoginAt(int user_id,
                                           const std::string &last_login_at) {
  Statement statement(db_, "UPDATE users SET last_login_at = ?2, updated_at = "
                           "CURRENT_TIMESTAMP WHERE id = ?1;");
  statement.BindInt(1, user_id);
  statement.BindText(2, last_login_at);
  statement.StepDone();
}

void AuthRepository::InsertWebAuthnCredential(
    const WebAuthnCredentialRecord &credential) {
  Statement statement(db_, "INSERT INTO webauthn_credentials("
                           " user_id, credential_id, public_key, counter, "
                           "transports_json, updated_at"
                           ") VALUES (?1, ?2, ?3, ?4, ?5, CURRENT_TIMESTAMP);");
  statement.BindInt(1, credential.user_id);
  statement.BindText(2, credential.credential_id);
  statement.BindText(3, credential.public_key);
  statement.BindInt(4, static_cast<int>(credential.counter));
  statement.BindText(5, credential.transports_json);
  statement.StepDone();
}

void AuthRepository::UpdateWebAuthnCredentialCounter(
    const std::string &credential_id, std::uint32_t counter,
    const std::string &last_used_at) {
  Statement statement(
      db_,
      "UPDATE webauthn_credentials "
      "SET counter = ?2, last_used_at = ?3, updated_at = CURRENT_TIMESTAMP "
      "WHERE credential_id = ?1;");
  statement.BindText(1, credential_id);
  statement.BindInt(2, static_cast<int>(counter));
  statement.BindText(3, last_used_at);
  statement.StepDone();
}

std::vector<WebAuthnCredentialRecord>
AuthRepository::LoadWebAuthnCredentialsForUser(int user_id) const {
  Statement statement(
      db_, "SELECT id, user_id, credential_id, public_key, counter, "
           "transports_json, "
           "created_at, updated_at, last_used_at "
           "FROM webauthn_credentials WHERE user_id = ?1 ORDER BY id ASC;");
  statement.BindInt(1, user_id);
  std::vector<WebAuthnCredentialRecord> credentials;
  while (statement.StepRow()) {
    credentials.push_back(ReadWebAuthnCredential(statement.raw()));
  }
  return credentials;
}

std::optional<WebAuthnCredentialRecord>
AuthRepository::LoadWebAuthnCredentialById(
    const std::string &credential_id) const {
  Statement statement(db_,
                      "SELECT id, user_id, credential_id, public_key, counter, "
                      "transports_json, "
                      "created_at, updated_at, last_used_at "
                      "FROM webauthn_credentials WHERE credential_id = ?1;");
  statement.BindText(1, credential_id);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadWebAuthnCredential(statement.raw());
}

bool AuthRepository::DeleteWebAuthnCredential(int user_id,
                                              int credential_row_id) {
  Statement statement(
      db_, "DELETE FROM webauthn_credentials WHERE id = ?1 AND user_id = ?2;");
  statement.BindInt(1, credential_row_id);
  statement.BindInt(2, user_id);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

RegistrationInviteRecord AuthRepository::CreateRegistrationInvite(
    int created_by_user_id, const std::string &token_hash,
    const std::string &expires_at, int target_user_id) {
  Statement statement(
      db_, "INSERT INTO registration_invites(token_hash, created_by_user_id, "
           "expires_at, target_user_id) VALUES (?1, ?2, ?3, ?4);");
  statement.BindText(1, token_hash);
  statement.BindInt(2, created_by_user_id);
  statement.BindText(3, expires_at);
  statement.BindInt(4, target_user_id);
  statement.StepDone();
  return *LoadRegistrationInviteByTokenHash(token_hash);
}

std::optional<RegistrationInviteRecord>
AuthRepository::LoadRegistrationInviteByTokenHash(
    const std::string &token_hash) const {
  Statement statement(
      db_, "SELECT id, token_hash, created_by_user_id, expires_at, created_at, "
           "used_by_user_id, used_at, revoked_at, target_user_id "
           "FROM registration_invites WHERE token_hash = ?1;");
  statement.BindText(1, token_hash);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadRegistrationInvite(statement.raw());
}

std::vector<RegistrationInviteRecord>
AuthRepository::LoadActiveRegistrationInvites() const {
  Statement statement(
      db_, "SELECT id, token_hash, created_by_user_id, expires_at, created_at, "
           "used_by_user_id, used_at, revoked_at, target_user_id "
           "FROM registration_invites "
           "WHERE revoked_at = '' AND used_at = '' AND expires_at >= "
           "CURRENT_TIMESTAMP "
           "ORDER BY created_at DESC, id DESC;");
  std::vector<RegistrationInviteRecord> invites;
  while (statement.StepRow()) {
    invites.push_back(ReadRegistrationInvite(statement.raw()));
  }
  return invites;
}

bool AuthRepository::RevokeRegistrationInvite(int invite_id,
                                              const std::string &revoked_at) {
  Statement statement(db_,
                      "UPDATE registration_invites "
                      "SET revoked_at = ?2 "
                      "WHERE id = ?1 AND revoked_at = '' AND used_at = '';");
  statement.BindInt(1, invite_id);
  statement.BindText(2, revoked_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

std::optional<UserRecord> AuthRepository::EnrollInvitedCredential(
    const std::string &hash, const std::string &username, int target_id, InvitedCredential credential) {
  Exec(db_, "BEGIN IMMEDIATE;");
  try {
    const auto invite = LoadRegistrationInviteByTokenHash(hash);
    auto user = LoadUserByUsername(username);
    if (!invite || invite->target_user_id != target_id ||
        (target_id == 0 ? user.has_value() :
         (!user || user->disabled || user->id != target_id))) {
      Exec(db_, "ROLLBACK;");
      return std::nullopt;
    }
    if (!user) {
      Statement create(db_, "INSERT INTO users(username,role,updated_at) "
                            "VALUES (?1,'user',CURRENT_TIMESTAMP);");
      create.BindText(1, username);
      create.StepDone();
      user = LoadUserById(static_cast<int>(sqlite3_last_insert_rowid(db_)));
    }
    const auto* key = std::get_if<UserSshKeyRecord>(&credential);
    // Check revoked keys too. Recovery requires a fresh credential.
    Statement known(db_, key ? "SELECT 1 FROM user_ssh_keys WHERE user_id=?1 AND fingerprint=?2;"
                             : "SELECT 1 FROM webauthn_credentials WHERE credential_id=?1;");
    if (key) {
      known.BindInt(1, user.value().id);
      known.BindText(2, key->fingerprint);
    } else {
      known.BindText(1, std::get<WebAuthnCredentialRecord>(credential).credential_id);
    }
    if (known.StepRow()) {
      Exec(db_, "ROLLBACK;");
      return std::nullopt;
    }
    Statement consume(db_, "UPDATE registration_invites SET used_by_user_id=?2, "
                           "used_at=CURRENT_TIMESTAMP WHERE token_hash=?1 AND used_at='' "
                           "AND revoked_at='' AND expires_at>=CURRENT_TIMESTAMP;");
    consume.BindText(1, hash);
    consume.BindInt(2, user.value().id);
    consume.StepDone();
    if (sqlite3_changes(db_) != 1) {
      Exec(db_, "ROLLBACK;");
      return std::nullopt;
    }
    if (auto* ssh = std::get_if<UserSshKeyRecord>(&credential)) {
      ssh->user_id = user->id;
      InsertUserSshKey(*ssh);
    } else {
      auto& passkey = std::get<WebAuthnCredentialRecord>(credential);
      passkey.user_id = user->id;
      InsertWebAuthnCredential(passkey);
    }
    Exec(db_, "COMMIT;");
    return user;
  } catch (...) {
    Exec(db_, "ROLLBACK;");
    throw;
  }
}

void AuthRepository::InsertUserSshKey(const UserSshKeyRecord &ssh_key) {
  Statement statement(
      db_, "INSERT INTO user_ssh_keys(user_id, label, public_key, fingerprint) "
           "VALUES (?1, ?2, ?3, ?4);");
  statement.BindInt(1, ssh_key.user_id);
  statement.BindText(2, ssh_key.label);
  statement.BindText(3, ssh_key.public_key);
  statement.BindText(4, ssh_key.fingerprint);
  statement.StepDone();
}

std::vector<UserSshKeyRecord>
AuthRepository::LoadActiveUserSshKeys(int user_id) const {
  Statement statement(
      db_, "SELECT id, user_id, label, public_key, fingerprint, created_at, "
           "revoked_at, last_used_at "
           "FROM user_ssh_keys WHERE user_id = ?1 AND revoked_at = '' ORDER BY "
           "id ASC;");
  statement.BindInt(1, user_id);
  std::vector<UserSshKeyRecord> ssh_keys;
  while (statement.StepRow()) {
    ssh_keys.push_back(ReadUserSshKey(statement.raw()));
  }
  return ssh_keys;
}

std::optional<UserSshKeyRecord>
AuthRepository::LoadActiveUserSshKeyByFingerprint(
    int user_id, const std::string &fingerprint) const {
  Statement statement(
      db_, "SELECT id, user_id, label, public_key, fingerprint, created_at, "
           "revoked_at, last_used_at "
           "FROM user_ssh_keys WHERE user_id = ?1 AND fingerprint = ?2 AND "
           "revoked_at = '';");
  statement.BindInt(1, user_id);
  statement.BindText(2, fingerprint);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadUserSshKey(statement.raw());
}

std::optional<UserSshKeyRecord>
AuthRepository::LoadActiveUserSshKeyById(int ssh_key_id) const {
  Statement statement(
      db_, "SELECT id, user_id, label, public_key, fingerprint, created_at, "
           "revoked_at, last_used_at "
           "FROM user_ssh_keys WHERE id = ?1 AND revoked_at = '';");
  statement.BindInt(1, ssh_key_id);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadUserSshKey(statement.raw());
}

bool AuthRepository::RevokeUserSshKey(int ssh_key_id,
                                      const std::string &revoked_at) {
  Statement statement(db_, "UPDATE user_ssh_keys SET revoked_at = ?2 WHERE id "
                           "= ?1 AND revoked_at = '';");
  statement.BindInt(1, ssh_key_id);
  statement.BindText(2, revoked_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

void AuthRepository::TouchUserSshKey(int ssh_key_id,
                                     const std::string &last_used_at) {
  Statement statement(
      db_, "UPDATE user_ssh_keys SET last_used_at = ?2 WHERE id = ?1;");
  statement.BindInt(1, ssh_key_id);
  statement.BindText(2, last_used_at);
  statement.StepDone();
}

bool AuthRepository::InsertAuthSession(const AuthSessionRecord &session) {
  // Check the SSH key in the insert itself so revocation can race with signing.
  Statement statement(
      db_,
      "INSERT INTO auth_sessions(token_hash, user_id, session_kind, plane_name, "
      "expires_at, last_used_at, login_link_id, ssh_key_id) "
      "SELECT ?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8 "
      "WHERE (?3 NOT IN ('cli', 'ssh') AND ?8 = 0) OR "
      "(?3 IN ('cli', 'ssh') AND EXISTS ("
      "SELECT 1 FROM user_ssh_keys AS key JOIN users ON users.id = key.user_id "
      "WHERE key.id = ?8 AND key.user_id = ?2 AND key.revoked_at = '' "
      "AND users.disabled = 0)) RETURNING 1;");
  statement.BindText(1, session.token_hash);
  statement.BindInt(2, session.user_id);
  statement.BindText(3, session.session_kind);
  statement.BindText(4, session.plane_name);
  statement.BindText(5, session.expires_at);
  statement.BindText(6, session.last_used_at);
  statement.BindInt(7, session.login_link_id);
  statement.BindInt(8, session.ssh_key_id);
  if (!statement.StepRow()) {
    return false;
  }
  statement.StepDone();
  return true;
}

namespace {

// Old SSH sessions have no key binding and must sign in again.
constexpr const char *kActiveSshSession =
    " AND (session_kind NOT IN ('cli', 'ssh') OR EXISTS ("
    "SELECT 1 FROM user_ssh_keys AS key JOIN users ON users.id = key.user_id "
    "WHERE key.id = auth_sessions.ssh_key_id AND key.user_id = auth_sessions.user_id "
    "AND key.revoked_at = '' AND users.disabled = 0))";

}  // namespace

std::optional<AuthSessionRecord> AuthRepository::LoadActiveAuthSession(
    const std::string &token_hash,
    const std::optional<std::string> &session_kind,
    const std::optional<std::string> &plane_name) const {
  std::string sql = "SELECT token_hash, user_id, session_kind, plane_name, "
                    "expires_at, created_at, "
                    "revoked_at, last_used_at, login_link_id, ssh_key_id "
                    "FROM auth_sessions WHERE token_hash = ?1 AND revoked_at = '' "
                    "AND expires_at >= CURRENT_TIMESTAMP";
  if (session_kind.has_value()) {
    sql += " AND session_kind = ?2";
  }
  if (plane_name.has_value()) {
    sql += session_kind.has_value() ? " AND plane_name = ?3"
                                    : " AND plane_name = ?2";
  }
  sql += kActiveSshSession;
  sql += ";";
  Statement statement(db_, sql);
  statement.BindText(1, token_hash);
  int next_index = 2;
  if (session_kind.has_value()) {
    statement.BindText(next_index++, *session_kind);
  }
  if (plane_name.has_value()) {
    statement.BindText(next_index++, *plane_name);
  }
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadAuthSession(statement.raw());
}

std::vector<AuthSessionRecord>
AuthRepository::LoadActiveAuthSessionsForUser(int user_id) const {
  const std::string sql =
      std::string("SELECT token_hash, user_id, session_kind, plane_name, expires_at, "
                  "created_at, revoked_at, last_used_at, login_link_id, ssh_key_id "
                  "FROM auth_sessions WHERE user_id = ?1 AND revoked_at = '' "
                  "AND expires_at >= CURRENT_TIMESTAMP") +
      kActiveSshSession + " ORDER BY created_at DESC, token_hash ASC;";
  Statement statement(db_, sql);
  statement.BindInt(1, user_id);
  std::vector<AuthSessionRecord> sessions;
  while (statement.StepRow()) {
    sessions.push_back(ReadAuthSession(statement.raw()));
  }
  return sessions;
}

bool AuthRepository::RevokeAuthSession(const std::string &token_hash,
                                       const std::string &revoked_at) {
  Statement statement(db_, "UPDATE auth_sessions SET revoked_at = ?2 WHERE "
                           "token_hash = ?1 AND revoked_at = '';");
  statement.BindText(1, token_hash);
  statement.BindText(2, revoked_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

int AuthRepository::RevokeAuthSessionsForUser(int user_id,
                                              const std::string &revoked_at) {
  Statement statement(db_, "UPDATE auth_sessions SET revoked_at = ?2 WHERE "
                           "user_id = ?1 AND revoked_at = '';");
  statement.BindInt(1, user_id);
  statement.BindText(2, revoked_at);
  statement.StepDone();
  return sqlite3_changes(db_);
}

bool AuthRepository::TouchAuthSession(const std::string &token_hash,
                                      const std::string &last_used_at) {
  Statement statement(
      db_, "UPDATE auth_sessions SET last_used_at = ?2 WHERE token_hash = ?1;");
  statement.BindText(1, token_hash);
  statement.BindText(2, last_used_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

namespace {

constexpr const char *kLoginLinkColumns =
    "SELECT id, user_id, token_hash, label, expires_at, max_uses, use_count, "
    "created_at, last_used_at, last_used_ip, revoked_at FROM login_links ";

}  // namespace

LoginLinkRecord AuthRepository::InsertLoginLink(const LoginLinkRecord &link) {
  Statement statement(db_, "INSERT INTO login_links(user_id, token_hash, "
                           "label, expires_at, max_uses) "
                           "VALUES (?1, ?2, ?3, ?4, ?5);");
  statement.BindInt(1, link.user_id);
  statement.BindText(2, link.token_hash);
  statement.BindText(3, link.label);
  statement.BindText(4, link.expires_at);
  statement.BindInt(5, link.max_uses);
  statement.StepDone();
  return *LoadLoginLinkById(static_cast<int>(sqlite3_last_insert_rowid(db_)));
}

std::vector<LoginLinkRecord>
AuthRepository::LoadLoginLinksForUser(int user_id) const {
  Statement statement(db_, std::string(kLoginLinkColumns) +
                               "WHERE user_id = ?1 AND revoked_at = '' "
                               "AND expires_at >= CURRENT_TIMESTAMP "
                               "ORDER BY created_at DESC, id DESC;");
  statement.BindInt(1, user_id);
  std::vector<LoginLinkRecord> links;
  while (statement.StepRow()) {
    links.push_back(ReadLoginLink(statement.raw()));
  }
  return links;
}

std::optional<LoginLinkRecord>
AuthRepository::LoadLoginLinkById(int link_id) const {
  Statement statement(db_, std::string(kLoginLinkColumns) + "WHERE id = ?1;");
  statement.BindInt(1, link_id);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadLoginLink(statement.raw());
}

std::optional<LoginLinkRecord>
AuthRepository::UseLoginLink(const std::string &token_hash,
                             const std::string &used_at,
                             const std::string &used_ip) {
  // One statement checks and counts the use, so two parallel requests cannot
  // both take the last use.
  Statement update(db_, "UPDATE login_links SET use_count = use_count + 1, "
                        "last_used_at = ?2, last_used_ip = ?3 "
                        "WHERE token_hash = ?1 AND revoked_at = '' "
                        "AND expires_at >= CURRENT_TIMESTAMP "
                        "AND use_count < max_uses;");
  update.BindText(1, token_hash);
  update.BindText(2, used_at);
  update.BindText(3, used_ip);
  update.StepDone();
  if (sqlite3_changes(db_) == 0) {
    return std::nullopt;
  }
  Statement select(db_,
                   std::string(kLoginLinkColumns) + "WHERE token_hash = ?1;");
  select.BindText(1, token_hash);
  if (!select.StepRow()) {
    return std::nullopt;
  }
  return ReadLoginLink(select.raw());
}

std::optional<int>
AuthRepository::RevokeLoginLink(int user_id, int link_id,
                                const std::string &revoked_at) {
  Exec(db_, "BEGIN IMMEDIATE;");
  try {
    Statement link(db_, "UPDATE login_links SET revoked_at = ?3 "
                        "WHERE id = ?1 AND user_id = ?2 AND revoked_at = '';");
    link.BindInt(1, link_id);
    link.BindInt(2, user_id);
    link.BindText(3, revoked_at);
    link.StepDone();
    if (sqlite3_changes(db_) == 0) {
      Exec(db_, "ROLLBACK;");
      return std::nullopt;
    }
    Statement sessions(db_, "UPDATE auth_sessions SET revoked_at = ?2 "
                            "WHERE login_link_id = ?1 AND revoked_at = '';");
    sessions.BindInt(1, link_id);
    sessions.BindText(2, revoked_at);
    sessions.StepDone();
    const int revoked = sqlite3_changes(db_);
    Exec(db_, "COMMIT;");
    return revoked;
  } catch (...) {
    Exec(db_, "ROLLBACK;");
    throw;
  }
}

void AuthRepository::InsertServiceAccount(const ServiceAccountRecord &account) {
  Statement statement(db_, "INSERT INTO service_accounts(id, name, token_hash, "
                           "owner_user_id, plane_name, "
                           "scopes_json, expires_at, last_used_at) VALUES (?1, "
                           "?2, ?3, ?4, ?5, ?6, ?7, ?8);");
  statement.BindText(1, account.id);
  statement.BindText(2, account.name);
  statement.BindText(3, account.token_hash);
  statement.BindOptionalInt(4, account.owner_user_id > 0
                                   ? std::optional(account.owner_user_id)
                                   : std::nullopt);
  statement.BindText(5, account.plane_name);
  statement.BindText(6, account.scopes_json);
  statement.BindText(7, account.expires_at);
  statement.BindText(8, account.last_used_at);
  statement.StepDone();
}

void AuthRepository::UpsertServiceAccount(const ServiceAccountRecord &account) {
  Statement statement(
      db_,
      "INSERT INTO service_accounts(id, name, token_hash, owner_user_id, "
      "plane_name, "
      "scopes_json, expires_at, last_used_at) VALUES (?1, ?2, ?3, ?4, ?5, ?6, "
      "?7, ?8) "
      "ON CONFLICT(name) DO UPDATE SET token_hash = excluded.token_hash, "
      "owner_user_id = excluded.owner_user_id, plane_name = "
      "excluded.plane_name, "
      "scopes_json = excluded.scopes_json, expires_at = excluded.expires_at, "
      "rotated_at = CURRENT_TIMESTAMP, revoked_at = '', "
      "last_used_at = excluded.last_used_at;");
  statement.BindText(1, account.id);
  statement.BindText(2, account.name);
  statement.BindText(3, account.token_hash);
  statement.BindOptionalInt(4, account.owner_user_id > 0
                                   ? std::optional(account.owner_user_id)
                                   : std::nullopt);
  statement.BindText(5, account.plane_name);
  statement.BindText(6, account.scopes_json);
  statement.BindText(7, account.expires_at);
  statement.BindText(8, account.last_used_at);
  statement.StepDone();
}

std::vector<ServiceAccountRecord>
AuthRepository::LoadServiceAccounts(bool include_revoked) const {
  Statement statement(
      db_, "SELECT id, name, token_hash, owner_user_id, plane_name, "
           "scopes_json, expires_at, "
           "created_at, rotated_at, revoked_at, last_used_at FROM "
           "service_accounts " +
               std::string(include_revoked ? "" : "WHERE revoked_at = '' ") +
               "ORDER BY created_at DESC, id DESC;");
  std::vector<ServiceAccountRecord> accounts;
  while (statement.StepRow())
    accounts.push_back(ReadServiceAccount(statement.raw()));
  return accounts;
}

std::optional<ServiceAccountRecord>
AuthRepository::LoadActiveServiceAccountByTokenHash(
    const std::string &token_hash) const {
  Statement statement(
      db_,
      "SELECT id, name, token_hash, owner_user_id, plane_name, scopes_json, "
      "expires_at, "
      "created_at, rotated_at, revoked_at, last_used_at FROM service_accounts "
      "WHERE token_hash = ?1 AND revoked_at = '' AND disabled = 0 "
      "AND datetime(expires_at) >= CURRENT_TIMESTAMP;");
  statement.BindText(1, token_hash);
  return statement.StepRow()
             ? std::optional(ReadServiceAccount(statement.raw()))
             : std::nullopt;
}

std::optional<ServiceAccountRecord>
AuthRepository::LoadServiceAccountById(const std::string &id) const {
  Statement statement(db_, "SELECT id, name, token_hash, owner_user_id, "
                           "plane_name, scopes_json, expires_at, "
                           "created_at, rotated_at, revoked_at, last_used_at "
                           "FROM service_accounts WHERE id = ?1;");
  statement.BindText(1, id);
  return statement.StepRow()
             ? std::optional(ReadServiceAccount(statement.raw()))
             : std::nullopt;
}

std::optional<ServiceAccountRecord>
AuthRepository::LoadServiceAccountByName(const std::string &name) const {
  Statement statement(db_, "SELECT id, name, token_hash, owner_user_id, "
                           "plane_name, scopes_json, expires_at, "
                           "created_at, rotated_at, revoked_at, last_used_at "
                           "FROM service_accounts WHERE name = ?1;");
  statement.BindText(1, name);
  return statement.StepRow()
             ? std::optional(ReadServiceAccount(statement.raw()))
             : std::nullopt;
}

bool AuthRepository::RotateServiceAccount(const std::string &id,
                                          const std::string &token_hash,
                                          const std::string &rotated_at) {
  Statement statement(
      db_, "UPDATE service_accounts SET token_hash = ?2, rotated_at = ?3 "
           "WHERE id = ?1 AND revoked_at = '';");
  statement.BindText(1, id);
  statement.BindText(2, token_hash);
  statement.BindText(3, rotated_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

bool AuthRepository::RevokeServiceAccount(const std::string &id,
                                          const std::string &revoked_at) {
  Statement statement(db_, "UPDATE service_accounts SET revoked_at = ?2 "
                           "WHERE id = ?1 AND revoked_at = '';");
  statement.BindText(1, id);
  statement.BindText(2, revoked_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

bool AuthRepository::TouchServiceAccount(const std::string &id,
                                         const std::string &last_used_at) {
  Statement statement(
      db_, "UPDATE service_accounts SET last_used_at = ?2 WHERE id = ?1;");
  statement.BindText(1, id);
  statement.BindText(2, last_used_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

void AuthRepository::InsertInstallationGrant(
    const InstallationGrantRecord &grant) {
  Statement statement(
      db_,
      "INSERT INTO installation_grants("
      "id,token_hash,plan_fingerprint,node_public_key_pem,"
      "node_key_fingerprint,account_manifest_json,expires_at,"
      "created_by_user_id) VALUES (?1,?2,?3,?4,?5,?6,?7,?8);");
  statement.BindText(1, grant.id);
  statement.BindText(2, grant.token_hash);
  statement.BindText(3, grant.plan_fingerprint);
  statement.BindText(4, grant.node_public_key_pem);
  statement.BindText(5, grant.node_key_fingerprint);
  statement.BindText(6, grant.account_manifest_json);
  statement.BindText(7, grant.expires_at);
  statement.BindOptionalInt(
      8, grant.created_by_user_id > 0
             ? std::optional(grant.created_by_user_id)
             : std::nullopt);
  statement.StepDone();
}

std::optional<InstallationGrantRecord>
AuthRepository::LoadActiveInstallationGrantByTokenHash(
    const std::string &token_hash) const {
  Statement statement(
      db_,
      "SELECT id,token_hash,plan_fingerprint,node_public_key_pem,"
      "node_key_fingerprint,account_manifest_json,expires_at,"
      "created_by_user_id,exchange_id,response_envelope_json,receipt_hash,"
      "created_at,exchanged_at,acknowledged_at,revoked_at "
      "FROM installation_grants WHERE token_hash=?1 AND revoked_at='' "
      "AND acknowledged_at='' AND datetime(expires_at)>=CURRENT_TIMESTAMP;");
  statement.BindText(1, token_hash);
  return statement.StepRow()
             ? std::optional(ReadInstallationGrant(statement.raw()))
             : std::nullopt;
}

std::optional<InstallationGrantRecord>
AuthRepository::LoadInstallationGrantById(const std::string &id) const {
  Statement statement(
      db_,
      "SELECT id,token_hash,plan_fingerprint,node_public_key_pem,"
      "node_key_fingerprint,account_manifest_json,expires_at,"
      "created_by_user_id,exchange_id,response_envelope_json,receipt_hash,"
      "created_at,exchanged_at,acknowledged_at,revoked_at "
      "FROM installation_grants WHERE id=?1;");
  statement.BindText(1, id);
  return statement.StepRow()
             ? std::optional(ReadInstallationGrant(statement.raw()))
             : std::nullopt;
}

std::vector<InstallationGrantRecord>
AuthRepository::LoadInstallationGrants(bool include_terminal) const {
  Statement statement(
      db_,
      "SELECT id,token_hash,plan_fingerprint,node_public_key_pem,"
      "node_key_fingerprint,account_manifest_json,expires_at,"
      "created_by_user_id,exchange_id,response_envelope_json,receipt_hash,"
      "created_at,exchanged_at,acknowledged_at,revoked_at "
      "FROM installation_grants " +
          std::string(include_terminal
                          ? ""
                          : "WHERE revoked_at='' AND acknowledged_at='' AND "
                            "datetime(expires_at)>=CURRENT_TIMESTAMP ") +
          "ORDER BY created_at DESC,id DESC;");
  std::vector<InstallationGrantRecord> grants;
  while (statement.StepRow())
    grants.push_back(ReadInstallationGrant(statement.raw()));
  return grants;
}

bool AuthRepository::CompleteInstallationGrantExchange(
    const std::string &id, const std::string &exchange_id,
    const std::string &response_envelope_json,
    const std::string &receipt_hash, const std::string &exchanged_at,
    const std::vector<ServiceAccountRecord> &accounts) {
  Statement update(
      db_,
      "UPDATE installation_grants SET exchange_id=?2,"
      "response_envelope_json=?3,receipt_hash=?4,exchanged_at=?5 "
      "WHERE id=?1 AND exchange_id='' AND revoked_at='' AND "
      "acknowledged_at='' AND datetime(expires_at)>=CURRENT_TIMESTAMP;");
  update.BindText(1, id);
  update.BindText(2, exchange_id);
  update.BindText(3, response_envelope_json);
  update.BindText(4, receipt_hash);
  update.BindText(5, exchanged_at);
  update.StepDone();
  if (sqlite3_changes(db_) == 0)
    return false;
  for (const auto &account : accounts)
    UpsertServiceAccount(account);
  return true;
}

bool AuthRepository::AcknowledgeInstallationGrant(
    const std::string &id, const std::string &receipt_hash,
    const std::string &acknowledged_at) {
  Statement statement(
      db_,
      "UPDATE installation_grants SET acknowledged_at=?3,"
      "response_envelope_json='' WHERE id=?1 AND receipt_hash=?2 AND "
      "exchange_id!='' AND acknowledged_at='' AND revoked_at='' AND "
      "datetime(expires_at)>=CURRENT_TIMESTAMP;");
  statement.BindText(1, id);
  statement.BindText(2, receipt_hash);
  statement.BindText(3, acknowledged_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

bool AuthRepository::RevokeInstallationGrant(
    const std::string &id, const std::string &revoked_at) {
  Statement statement(
      db_,
      "UPDATE installation_grants SET revoked_at=?2,"
      "response_envelope_json='' WHERE id=?1 AND revoked_at='' AND "
      "acknowledged_at='';");
  statement.BindText(1, id);
  statement.BindText(2, revoked_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

void AuthRepository::InsertAuthAuditEvent(
    const AuthAuditEventRecord &event) {
  Statement statement(
      db_,
      "INSERT INTO auth_audit_events(event_type,outcome,actor_user_id,"
      "grant_id,remote_addr,detail_json) VALUES (?1,?2,?3,?4,?5,?6);");
  statement.BindText(1, event.event_type);
  statement.BindText(2, event.outcome);
  statement.BindOptionalInt(
      3, event.actor_user_id > 0 ? std::optional(event.actor_user_id)
                                : std::nullopt);
  statement.BindText(4, event.grant_id);
  statement.BindText(5, event.remote_addr);
  statement.BindText(6, event.detail_json);
  statement.StepDone();
}

std::vector<AuthAuditEventRecord> AuthRepository::LoadAuthAuditEvents(
    const std::optional<std::string> &grant_id, int limit) const {
  const int bounded_limit = std::max(1, std::min(limit, 1000));
  Statement statement(
      db_,
      "SELECT id,event_type,outcome,actor_user_id,grant_id,remote_addr,"
      "detail_json,created_at FROM auth_audit_events " +
          std::string(grant_id.has_value() ? "WHERE grant_id=?1 " : "") +
          "ORDER BY created_at DESC,id DESC LIMIT " +
          std::to_string(bounded_limit) + ";");
  if (grant_id.has_value())
    statement.BindText(1, *grant_id);
  std::vector<AuthAuditEventRecord> events;
  while (statement.StepRow())
    events.push_back(ReadAuthAuditEvent(statement.raw()));
  return events;
}

void AuthRepository::UpsertSecuredConnectionUser(
    const SecuredConnectionUserRecord &user) {
  Statement statement(
      db_,
      "INSERT INTO secured_connection_users("
      "id, name, public_key, fingerprint, search_text, last_authorized_at, "
      "updated_at, revoked_at"
      ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, CURRENT_TIMESTAMP, ?7) "
      "ON CONFLICT(id) DO UPDATE SET "
      "name = excluded.name, public_key = excluded.public_key, "
      "fingerprint = excluded.fingerprint, search_text = excluded.search_text, "
      "updated_at = CURRENT_TIMESTAMP, revoked_at = excluded.revoked_at;");
  statement.BindText(1, user.id);
  statement.BindText(2, user.name);
  statement.BindText(3, user.public_key);
  statement.BindText(4, user.fingerprint);
  statement.BindText(5, user.search_text);
  statement.BindText(6, user.last_authorized_at);
  statement.BindText(7, user.revoked_at);
  statement.StepDone();
}

std::optional<SecuredConnectionUserRecord>
AuthRepository::LoadActiveSecuredConnectionUser(
    const std::string &user_id) const {
  Statement statement(
      db_, "SELECT id, name, public_key, fingerprint, search_text, "
           "last_authorized_at, "
           "created_at, updated_at, revoked_at "
           "FROM secured_connection_users WHERE id = ?1 AND revoked_at = '';");
  statement.BindText(1, user_id);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadSecuredConnectionUser(statement.raw());
}

std::optional<SecuredConnectionUserRecord>
AuthRepository::LoadActiveSecuredConnectionUserByNameAndFingerprint(
    const std::string &name, const std::string &fingerprint) const {
  Statement statement(
      db_, "SELECT id, name, public_key, fingerprint, search_text, "
           "last_authorized_at, "
           "created_at, updated_at, revoked_at "
           "FROM secured_connection_users "
           "WHERE name = ?1 AND fingerprint = ?2 AND revoked_at = '';");
  statement.BindText(1, name);
  statement.BindText(2, fingerprint);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadSecuredConnectionUser(statement.raw());
}

std::optional<SecuredConnectionUserRecord>
AuthRepository::LoadActiveSecuredConnectionUserByFingerprint(
    const std::string &fingerprint) const {
  Statement statement(db_, "SELECT id, name, public_key, fingerprint, "
                           "search_text, last_authorized_at, "
                           "created_at, updated_at, revoked_at "
                           "FROM secured_connection_users "
                           "WHERE fingerprint = ?1 AND revoked_at = '';");
  statement.BindText(1, fingerprint);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadSecuredConnectionUser(statement.raw());
}

std::vector<SecuredConnectionUserRecord>
AuthRepository::LoadSecuredConnectionUsers(
    const std::optional<std::string> &search, bool include_revoked) const {
  std::string sql = "SELECT id, name, public_key, fingerprint, search_text, "
                    "last_authorized_at, "
                    "created_at, updated_at, revoked_at "
                    "FROM secured_connection_users WHERE 1 = 1";
  if (!include_revoked) {
    sql += " AND revoked_at = ''";
  }
  if (search.has_value() && !search->empty()) {
    sql += " AND lower(id || ' ' || name || ' ' || public_key || ' ' || "
           "fingerprint || "
           "' ' || search_text || ' ' || last_authorized_at || ' ' || "
           "created_at || "
           "' ' || updated_at) LIKE lower(?1)";
  }
  sql += " ORDER BY name ASC, created_at ASC, id ASC;";
  Statement statement(db_, sql);
  if (search.has_value() && !search->empty()) {
    statement.BindText(1, "%" + *search + "%");
  }
  std::vector<SecuredConnectionUserRecord> users;
  while (statement.StepRow()) {
    users.push_back(ReadSecuredConnectionUser(statement.raw()));
  }
  return users;
}

bool AuthRepository::RevokeSecuredConnectionUser(
    const std::string &user_id, const std::string &revoked_at) {
  Statement statement(db_,
                      "UPDATE secured_connection_users "
                      "SET revoked_at = ?2, updated_at = CURRENT_TIMESTAMP "
                      "WHERE id = ?1 AND revoked_at = '';");
  statement.BindText(1, user_id);
  statement.BindText(2, revoked_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

void AuthRepository::TouchSecuredConnectionUser(
    const std::string &user_id, const std::string &last_authorized_at) {
  Statement statement(
      db_, "UPDATE secured_connection_users "
           "SET last_authorized_at = ?2, updated_at = CURRENT_TIMESTAMP "
           "WHERE id = ?1;");
  statement.BindText(1, user_id);
  statement.BindText(2, last_authorized_at);
  statement.StepDone();
}

void AuthRepository::InsertSecuredConnectionSession(
    const SecuredConnectionSessionRecord &session) {
  Statement statement(db_,
                      "INSERT INTO secured_connection_sessions("
                      "token_hash, user_id, plane_name, expires_at, last_used_at"
                      ") VALUES (?1, ?2, ?3, ?4, ?5);");
  statement.BindText(1, session.token_hash);
  statement.BindText(2, session.user_id);
  statement.BindText(3, session.plane_name);
  statement.BindText(4, session.expires_at);
  statement.BindText(5, session.last_used_at);
  statement.StepDone();
}

std::optional<SecuredConnectionSessionRecord>
AuthRepository::LoadActiveSecuredConnectionSession(
    const std::string &token_hash, const std::string &plane_name) const {
  Statement statement(
      db_, "SELECT token_hash, user_id, plane_name, expires_at, created_at, "
           "revoked_at, last_used_at "
           "FROM secured_connection_sessions "
           "WHERE token_hash = ?1 AND plane_name = ?2 AND revoked_at = '' "
           "AND expires_at >= CURRENT_TIMESTAMP;");
  statement.BindText(1, token_hash);
  statement.BindText(2, plane_name);
  if (!statement.StepRow()) {
    return std::nullopt;
  }
  return ReadSecuredConnectionSession(statement.raw());
}

bool AuthRepository::TouchSecuredConnectionSession(
    const std::string &token_hash, const std::string &last_used_at) {
  Statement statement(db_, "UPDATE secured_connection_sessions SET "
                           "last_used_at = ?2 WHERE token_hash = ?1;");
  statement.BindText(1, token_hash);
  statement.BindText(2, last_used_at);
  statement.StepDone();
  return sqlite3_changes(db_) > 0;
}

void AuthRepository::InsertSecuredConnectionAuthLog(
    const SecuredConnectionAuthLogRecord &log) {
  Statement statement(
      db_, "INSERT INTO secured_connection_auth_log("
           "plane_name, user_id, user_name, fingerprint, event_type, outcome, "
           "remote_addr, message, payload_json"
           ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9);");
  statement.BindText(1, log.plane_name);
  statement.BindText(2, log.user_id);
  statement.BindText(3, log.user_name);
  statement.BindText(4, log.fingerprint);
  statement.BindText(5, log.event_type);
  statement.BindText(6, log.outcome);
  statement.BindText(7, log.remote_addr);
  statement.BindText(8, log.message);
  statement.BindText(9, log.payload_json.empty() ? std::string("{}")
                                                 : log.payload_json);
  statement.StepDone();
}

std::vector<SecuredConnectionAuthLogRecord>
AuthRepository::LoadSecuredConnectionAuthLog(
    const std::optional<std::string> &plane_name,
    const std::optional<std::string> &user_id, int limit) const {
  std::string sql = "SELECT id, plane_name, user_id, user_name, fingerprint, "
                    "event_type, outcome, "
                    "remote_addr, message, created_at, payload_json "
                    "FROM secured_connection_auth_log WHERE 1 = 1";
  int next_index = 1;
  if (plane_name.has_value() && !plane_name->empty()) {
    sql += " AND plane_name = ?" + std::to_string(next_index++);
  }
  if (user_id.has_value() && !user_id->empty()) {
    sql += " AND user_id = ?" + std::to_string(next_index++);
  }
  sql += " ORDER BY created_at DESC, id DESC LIMIT ?" +
         std::to_string(next_index) + ";";
  Statement statement(db_, sql);
  next_index = 1;
  if (plane_name.has_value() && !plane_name->empty()) {
    statement.BindText(next_index++, *plane_name);
  }
  if (user_id.has_value() && !user_id->empty()) {
    statement.BindText(next_index++, *user_id);
  }
  statement.BindInt(next_index, limit <= 0 ? 100 : limit);
  std::vector<SecuredConnectionAuthLogRecord> logs;
  while (statement.StepRow()) {
    logs.push_back(ReadSecuredConnectionAuthLog(statement.raw()));
  }
  return logs;
}

UserRecord AuthRepository::ReadUser(sqlite3_stmt *statement) {
  return UserRecord{
      sqlite3_column_int(statement, 0), ToColumnText(statement, 1),
      ToColumnText(statement, 2),       ToColumnText(statement, 3),
      ToColumnText(statement, 4),       ToColumnText(statement, 5),
      sqlite3_column_int(statement, 6) != 0,
  };
}

WebAuthnCredentialRecord
AuthRepository::ReadWebAuthnCredential(sqlite3_stmt *statement) {
  return WebAuthnCredentialRecord{
      sqlite3_column_int(statement, 0),
      sqlite3_column_int(statement, 1),
      ToColumnText(statement, 2),
      ToColumnText(statement, 3),
      static_cast<std::uint32_t>(sqlite3_column_int(statement, 4)),
      ToColumnText(statement, 5),
      ToColumnText(statement, 6),
      ToColumnText(statement, 7),
      ToColumnText(statement, 8),
  };
}

RegistrationInviteRecord
AuthRepository::ReadRegistrationInvite(sqlite3_stmt *statement) {
  return RegistrationInviteRecord{
      sqlite3_column_int(statement, 0), ToColumnText(statement, 1),
      sqlite3_column_int(statement, 2), ToColumnText(statement, 3),
      ToColumnText(statement, 4),       ToOptionalColumnInt(statement, 5),
      ToColumnText(statement, 6),       ToColumnText(statement, 7),
      sqlite3_column_int(statement, 8),
  };
}

UserSshKeyRecord AuthRepository::ReadUserSshKey(sqlite3_stmt *statement) {
  return UserSshKeyRecord{
      sqlite3_column_int(statement, 0), sqlite3_column_int(statement, 1),
      ToColumnText(statement, 2),       ToColumnText(statement, 3),
      ToColumnText(statement, 4),       ToColumnText(statement, 5),
      ToColumnText(statement, 6),       ToColumnText(statement, 7),
  };
}

AuthSessionRecord AuthRepository::ReadAuthSession(sqlite3_stmt *statement) {
  return AuthSessionRecord{
      ToColumnText(statement, 0),
      sqlite3_column_int(statement, 1),
      ToColumnText(statement, 2),
      ToColumnText(statement, 3),
      ToColumnText(statement, 4),
      ToColumnText(statement, 5),
      ToColumnText(statement, 6),
      ToColumnText(statement, 7),
      "",
      sqlite3_column_int(statement, 8),
      sqlite3_column_int(statement, 9),
  };
}

LoginLinkRecord AuthRepository::ReadLoginLink(sqlite3_stmt *statement) {
  return LoginLinkRecord{
      sqlite3_column_int(statement, 0),
      sqlite3_column_int(statement, 1),
      ToColumnText(statement, 2),
      ToColumnText(statement, 3),
      ToColumnText(statement, 4),
      sqlite3_column_int(statement, 5),
      sqlite3_column_int(statement, 6),
      ToColumnText(statement, 7),
      ToColumnText(statement, 8),
      ToColumnText(statement, 9),
      ToColumnText(statement, 10),
  };
}

ServiceAccountRecord
AuthRepository::ReadServiceAccount(sqlite3_stmt *statement) {
  return ServiceAccountRecord{
      ToColumnText(statement, 0), ToColumnText(statement, 1),
      ToColumnText(statement, 2), sqlite3_column_int(statement, 3),
      ToColumnText(statement, 4), ToColumnText(statement, 5),
      ToColumnText(statement, 6), ToColumnText(statement, 7),
      ToColumnText(statement, 8), ToColumnText(statement, 9),
      ToColumnText(statement, 10)};
}

InstallationGrantRecord
AuthRepository::ReadInstallationGrant(sqlite3_stmt *statement) {
  return InstallationGrantRecord{
      ToColumnText(statement, 0),  ToColumnText(statement, 1),
      ToColumnText(statement, 2),  ToColumnText(statement, 3),
      ToColumnText(statement, 4),  ToColumnText(statement, 5),
      ToColumnText(statement, 6),  sqlite3_column_int(statement, 7),
      ToColumnText(statement, 8),  ToColumnText(statement, 9),
      ToColumnText(statement, 10), ToColumnText(statement, 11),
      ToColumnText(statement, 12), ToColumnText(statement, 13),
      ToColumnText(statement, 14)};
}

AuthAuditEventRecord
AuthRepository::ReadAuthAuditEvent(sqlite3_stmt *statement) {
  return AuthAuditEventRecord{
      sqlite3_column_int(statement, 0), ToColumnText(statement, 1),
      ToColumnText(statement, 2),       sqlite3_column_int(statement, 3),
      ToColumnText(statement, 4),       ToColumnText(statement, 5),
      ToColumnText(statement, 6),       ToColumnText(statement, 7)};
}

SecuredConnectionUserRecord
AuthRepository::ReadSecuredConnectionUser(sqlite3_stmt *statement) {
  return SecuredConnectionUserRecord{
      ToColumnText(statement, 0), ToColumnText(statement, 1),
      ToColumnText(statement, 2), ToColumnText(statement, 3),
      ToColumnText(statement, 4), ToColumnText(statement, 5),
      ToColumnText(statement, 6), ToColumnText(statement, 7),
      ToColumnText(statement, 8),
  };
}

SecuredConnectionSessionRecord
AuthRepository::ReadSecuredConnectionSession(sqlite3_stmt *statement) {
  return SecuredConnectionSessionRecord{
      ToColumnText(statement, 0), ToColumnText(statement, 1),
      ToColumnText(statement, 2), ToColumnText(statement, 3),
      ToColumnText(statement, 4), ToColumnText(statement, 5),
      ToColumnText(statement, 6),
  };
}

SecuredConnectionAuthLogRecord
AuthRepository::ReadSecuredConnectionAuthLog(sqlite3_stmt *statement) {
  return SecuredConnectionAuthLogRecord{
      sqlite3_column_int(statement, 0), ToColumnText(statement, 1),
      ToColumnText(statement, 2),       ToColumnText(statement, 3),
      ToColumnText(statement, 4),       ToColumnText(statement, 5),
      ToColumnText(statement, 6),       ToColumnText(statement, 7),
      ToColumnText(statement, 8),       ToColumnText(statement, 9),
      ToColumnText(statement, 10),
  };
}

} // namespace naim

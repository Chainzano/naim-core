#pragma once

#include <expected>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/auth/audit_actor.h"
#include "naim/control/infra/service_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The grants for the installation of a node. An administrator makes a grant,
// the installer changes it one time to access keys, and then acknowledges them.
// The grant names the public key that can read the secrets of the keys. A wrong
// body is an exception.
class InstallationGrants final {
 public:
  static constexpr int kMinLifetimeSeconds = 300;
  static constexpr int kMaxLifetimeSeconds = 3600;

  struct Request {
    std::string plan_fingerprint;
    std::string node_public_key_pem;
    // The access keys: name, plane_name, scopes and expires_at of each.
    nlohmann::json accounts;
    int lifetime_seconds = kMaxLifetimeSeconds;
  };
  struct NewGrant {
    naim::InstallationGrantRecord record;
    std::string token;
  };

  explicit InstallationGrants(naim::ControllerStore& store);

  // A SHA-256 hash in lowercase hex.
  static bool IsFingerprint(const std::string& value);
  // Makes a grant and does not save it. Throws if the key or an account is
  // wrong.
  static NewGrant Make(const Request& request);
  void Save(const NewGrant& grant, const AuditActor& actor);

  nlohmann::json List() const;
  // The result has the token of the grant. The database keeps only its hash.
  ServiceResult Create(const nlohmann::json& body, const AuditActor& actor);
  ServiceResult Revoke(const std::string& id, const AuditActor& actor);

  // The grant of an installer, or the refusal.
  std::expected<naim::InstallationGrantRecord, ServiceResult> Open(
      const std::optional<std::string>& token, const AuditActor& installer);
  // Gives new secrets to the access keys of the grant and encrypts them. A
  // second call with the same exchange_id gives the same answer.
  ServiceResult Exchange(const naim::InstallationGrantRecord& grant, const nlohmann::json& body,
                         const AuditActor& installer);
  // Ends the grant, and revokes its keys for the installation.
  ServiceResult Acknowledge(const std::string& id, const std::optional<std::string>& token,
                            const nlohmann::json& body, const AuditActor& installer);

  // The last events of the audit log for access, not only those of grants.
  nlohmann::json AuditLog() const;

 private:
  static nlohmann::json NormalizeAccounts(const nlohmann::json& accounts);
  static nlohmann::json Payload(const naim::InstallationGrantRecord& grant);
  std::optional<naim::InstallationGrantRecord> Find(const std::optional<std::string>& token) const;
  // The end of the keys that only the installation needs.
  void RevokeInstallationKeys(const naim::InstallationGrantRecord& grant,
                              const AuditActor& installer);
  ServiceResult RefuseExchange(const naim::InstallationGrantRecord& grant,
                               const std::string& reason, const std::string& exchange_id,
                               const AuditActor& installer);
  void Audit(const std::string& event, const std::string& outcome, const std::string& grant_id,
             const AuditActor& actor, const nlohmann::json& detail = nlohmann::json::object());

  naim::ControllerStore& store_;
};

}  // namespace naim::controller

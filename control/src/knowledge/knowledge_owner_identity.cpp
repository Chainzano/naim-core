#include "naim/control/knowledge/knowledge_owner_identity.h"

#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

namespace {

std::string Mac(const std::string& secret, const std::string& message, std::size_t size) {
  return naim::ComputeHmacSha256Hex(secret, message).substr(0, size);
}

}  // namespace

std::string KnowledgeOwnerIdentity::OwnerKey(std::string_view owner_kind,
                                             std::optional<int> owner_user_id) {
  if (owner_kind == "user") {
    return owner_user_id ? "user:" + std::to_string(*owner_user_id) : std::string{};
  }
  for (const std::string_view prefix :
       {"service_account:", "secured_connection:", "external_subject:"}) {
    if (owner_kind.starts_with(prefix) && owner_kind.size() > prefix.size()) {
      return std::string(owner_kind);
    }
  }
  return {};
}

std::string KnowledgeOwnerIdentity::Secret(const std::string& db_path) {
  naim::ControllerStore store(db_path);
  store.Initialize();
  // A read first: the write transaction runs only once per controller.
  if (auto secret = store.LoadKnowledgeOwnerSecret()) return *secret;
  return store.LoadOrCreateKnowledgeOwnerSecret();
}

std::string KnowledgeOwnerIdentity::OwnerScope(const std::string& secret,
                                               const std::string& plane_name,
                                               std::string_view owner_kind,
                                               std::optional<int> owner_user_id) {
  const auto owner_key = OwnerKey(owner_kind, owner_user_id);
  if (owner_key.empty() || plane_name.empty()) return {};
  if (owner_key.starts_with("external_subject:")) return owner_key;
  return "owner:" + Mac(secret, "owner\n" + plane_name + "\n" + owner_key, 64);
}

std::string KnowledgeOwnerIdentity::OwnerScopeOf(const std::string& db_path,
                                                 const std::string& plane_name,
                                                 std::string_view owner_kind,
                                                 std::optional<int> owner_user_id) {
  const auto owner_key = OwnerKey(owner_kind, owner_user_id);
  if (owner_key.empty() || plane_name.empty()) return {};
  if (owner_key.starts_with("external_subject:")) return owner_key;
  return OwnerScope(Secret(db_path), plane_name, owner_kind, owner_user_id);
}

std::string KnowledgeOwnerIdentity::SkillDataPlanePrefix(const std::string& secret,
                                                         const std::string& plane_name) {
  return "skill-data-" + Mac(secret, "plane\n" + plane_name, 16) + "-";
}

std::string KnowledgeOwnerIdentity::SkillDataBlockId(const std::string& secret,
                                                     const std::string& plane_name,
                                                     const std::string& owner_key,
                                                     const std::string& root_skill_id,
                                                     const std::string& key) {
  return SkillDataPlanePrefix(secret, plane_name) +
         Mac(secret, "owner-id\n" + plane_name + "\n" + owner_key, 32) + "-" +
         Mac(secret, "root\n" + root_skill_id, 16) + "-" + Mac(secret, "key\n" + key, 32);
}

}  // namespace naim::controller

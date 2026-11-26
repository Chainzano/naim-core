#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace naim::controller {

// The identity of the private Knowledge Vault data of a request owner: its
// owner key, its protected scope and the block ids of the data of program
// skills. The scope and the ids are HMAC-SHA256 values with a controller
// secret, so that nobody outside the controller can compute them.
class KnowledgeOwnerIdentity final {
 public:
  // "user:<id>", "service_account:<id>", "secured_connection:<hash>" or
  // "external_subject:<...>". Empty for an anonymous owner.
  static std::string OwnerKey(std::string_view owner_kind, std::optional<int> owner_user_id);

  // The controller secret of `db_path`; created on first use.
  static std::string Secret(const std::string& db_path);

  // The protected scope of the private data of an owner in a plane: the
  // subject scope of an external subject, else
  // "owner:<hex HMAC(secret, "owner\n" + plane + "\n" + owner key)>". Empty
  // for an anonymous owner.
  static std::string OwnerScope(const std::string& secret, const std::string& plane_name,
                                std::string_view owner_kind,
                                std::optional<int> owner_user_id);
  // The same; loads the secret only when the owner needs it.
  static std::string OwnerScopeOf(const std::string& db_path, const std::string& plane_name,
                                  std::string_view owner_kind,
                                  std::optional<int> owner_user_id);

  // "skill-data-<plane part>-": the prefix of all skill data blocks of a
  // plane.
  static std::string SkillDataPlanePrefix(const std::string& secret,
                                          const std::string& plane_name);
  // skill-data-<plane[:16]>-<plane and owner[:32]>-<root[:16]>-<key[:32]>
  static std::string SkillDataBlockId(const std::string& secret, const std::string& plane_name,
                                      const std::string& owner_key,
                                      const std::string& root_skill_id,
                                      const std::string& key);
};

}  // namespace naim::controller

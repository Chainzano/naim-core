#pragma once

#include <set>
#include <string>
#include <string_view>

#include "naim/security/crypto_utils.h"

namespace naim::controller {

inline const std::set<std::string>& ServiceAccountScopes() {
  static const std::set<std::string> scopes{
      "controller:read", "model-library:write", "planes:write", "training:write",
      "service-accounts:write", "hostd:write", "knowledge:read",
      "knowledge:write", "knowledge:delete", "knowledge:reconcile",
      "knowledge:archive:read",
      "subject:access", "skills:write", "plane:access",
      "installation:reconcile", "agents:manage", "agents:invoke",
      "policies:read", "policies:draft", "policies:publish", "policies:evaluate"};
  return scopes;
}

// One access key works for the REST API and for MCP. Keys issued before the
// unification keep their `naim_sa_` or `naim_mcp_` prefix.
inline bool IsAccessKeyToken(std::string_view token) {
  return token.starts_with("naim_key_") || token.starts_with("naim_sa_") ||
         token.starts_with("naim_mcp_");
}

inline std::string NewAccessKeySecret() {
  return "naim_key_" + naim::ComputeSha256Hex(naim::RandomTokenBase64(48));
}

// A key owned by a user cannot exceed that user's current role. Keys without
// a user owner (installer and system keys) have only their scopes.
inline bool OwnerRoleAllowsScope(std::string_view role, std::string_view scope) {
  if (role == "admin") return true;
  if (scope == "controller:read" || scope == "knowledge:read" ||
      scope == "knowledge:archive:read" || scope == "plane:access")
    return true;
  return role == "training_operator" && scope == "training:write";
}

// Modules with their own scopes. These scopes open no route of the REST API,
// and a key does not have them before its owner gives it the module. So a
// module here gives no new right to a key that exists.
inline bool HasOwnMcpScopes(std::string_view module) {
  static const std::set<std::string_view> modules{
      "nodes",      "campus",    "chat",
      "delegation", "scheduler", "knowledge-service",
      "notifications"};
  return modules.contains(module);
}

// The scope that an MCP module needs for read operations.
inline std::string McpModuleReadScope(std::string_view module) {
  if (HasOwnMcpScopes(module)) return "mcp:" + std::string(module) + ":read";
  return module == "knowledge" ? "knowledge:read" : "controller:read";
}

// The scope that an MCP module needs for change operations. Modules with
// read operations only return an empty string.
inline std::string McpModuleManageScope(std::string_view module) {
  if (module == "notifications") return "";
  if (HasOwnMcpScopes(module)) return "mcp:" + std::string(module) + ":manage";
  if (module == "planes") return "planes:write";
  if (module == "models") return "model-library:write";
  if (module == "training") return "training:write";
  if (module == "knowledge") return "knowledge:write";
  if (module == "skills") return "skills:write";
  return "";
}

// The role of the owner that a key needs for the change operations of an MCP
// module. Each user can chat and delegate tasks: the handlers keep the data of
// the users apart.
inline bool OwnerRoleAllowsMcpManage(std::string_view role, std::string_view module) {
  if (role == "admin" || module == "chat" || module == "delegation") return true;
  return module == "training" && role == "training_operator";
}

}  // namespace naim::controller

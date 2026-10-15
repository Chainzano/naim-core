#pragma once

#include <set>
#include <string>

namespace naim::controller {

inline const std::set<std::string>& ServiceAccountScopes() {
  static const std::set<std::string> scopes{
      "controller:read", "model-library:write", "planes:write", "training:write",
      "service-accounts:write", "hostd:write", "knowledge:read",
      "knowledge:write", "knowledge:delete", "knowledge:reconcile",
      "knowledge:archive:read",
      "subject:access", "skills:write", "plane:access",
      "installation:reconcile"};
  return scopes;
}

}  // namespace naim::controller

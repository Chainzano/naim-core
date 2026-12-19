#include "naim/control/auth/service_account_name.h"

#include <algorithm>
#include <cctype>

namespace naim::controller {

bool ServiceAccountName::IsValid(std::string_view name) {
  return !name.empty() && name.size() <= 128 && !IsMcpKey(name) &&
         std::ranges::all_of(name, [](unsigned char item) {
           return std::isalnum(item) || item == '.' || item == '_' || item == ':' || item == '-';
         });
}

bool ServiceAccountName::IsMcpKey(std::string_view name) {
  return name.starts_with(kMcpKeyPrefix);
}

std::string ServiceAccountName::OfMcpKey(std::string_view id) {
  return std::string(kMcpKeyPrefix).append(id);
}

}  // namespace naim::controller

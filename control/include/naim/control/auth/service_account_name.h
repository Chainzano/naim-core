#pragma once

#include <string>
#include <string_view>

namespace naim::controller {

// The names of the rows in service_accounts. An MCP key is also such a row.
// The prefix "key-" belongs to the MCP keys: only the owner of a key gets a
// new secret of it.
class ServiceAccountName final {
 public:
  // false: the name has wrong characters, or it belongs to the MCP keys.
  static bool IsValid(std::string_view name);
  static bool IsMcpKey(std::string_view name);
  static std::string OfMcpKey(std::string_view id);

 private:
  static constexpr std::string_view kMcpKeyPrefix = "key-";
};

}  // namespace naim::controller

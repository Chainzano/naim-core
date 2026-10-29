#include "naim/execution/hands_binding.h"
#include "naim/execution/workspace_file_protocol.h"
#include <stdexcept>

namespace naim::execution {
std::string hands_binding_id(std::string_view principal,
                             std::string_view task_id,
                             std::string_view grant_id,
                             std::string_view source_id) {
  for (const auto value : {principal, task_id, grant_id, source_id})
    if (value.empty() || value.find('\0') != std::string_view::npos)
      throw std::invalid_argument("A Hands binding requires exact principal, "
                                  "task, grant and source identities");
  return workspace_file_content_sha256(
      Json::array(
          {"naim.hands.binding.v1", principal, task_id, grant_id, source_id})
          .dump());
}
} // namespace naim::execution

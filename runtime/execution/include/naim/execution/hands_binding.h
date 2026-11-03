#pragma once
#include <string>
#include <string_view>

namespace naim::execution {
// A resource identity, not an authorization token. The trusted grant owner
// supplies all four values; a request cannot redefine the server's binding.
std::string hands_binding_id(std::string_view principal,
                             std::string_view task_id,
                             std::string_view grant_id,
                             std::string_view source_id);
} // namespace naim::execution

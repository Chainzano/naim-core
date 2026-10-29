#pragma once
#include "naim/execution/json.h"
#include "naim/execution/binary_codec.h"
#include "naim/execution/workspace_files.h"

namespace naim::execution {
inline constexpr std::size_t workspace_control_file_bytes = 256 * 1024;
bool is_workspace_file_operation(std::string_view operation);
bool workspace_file_operation_requires_write(std::string_view operation);
std::string workspace_file_content_sha256(std::string_view bytes);
// Used only after the workspace operation owner authenticates the caller.
Json workspace_file_operation(WorkspaceFiles &owner,
                              const std::string &operation,
                              const Json &request);
} // namespace naim::execution

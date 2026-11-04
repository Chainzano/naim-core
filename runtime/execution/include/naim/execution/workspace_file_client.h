#pragma once
#include "naim/execution/workspace_file_protocol.h"
#include <functional>

namespace naim::execution {
// The adapter must authenticate the fixed owner on each exchange. It must not
// queue an offline effect. A failed exchange is not repeated by this helper.
using WorkspaceFileExchange =
    std::function<Json(const std::string &, const Json &)>;
Json request_workspace_file(const WorkspaceFileExchange &exchange,
                            const std::string &operation, const Json &request,
                            std::size_t maximum_file_bytes = 64ULL * 1024 *
                                                             1024);
} // namespace naim::execution

#pragma once

#include <cstdint>
#include <string>

#include "naim/control/settings/controller_node_names.h"
#include "naim/core/platform_compat.h"

namespace naim::controller {

// Sends PlaneOfficeStream of Naim::Control to a client socket. The caller has
// authenticated the request, and PlaneOfficeStreamRequest has read it.
class PlaneOfficeStreamServer final {
 public:
  // Runs the stream of a plane on a client socket and closes the socket.
  static void Serve(naim::platform::SocketHandle client_fd, const std::string& db_path,
                    const ControllerNodeNames& nodes, const std::string& plane_name,
                    std::int64_t after);
};

}  // namespace naim::controller

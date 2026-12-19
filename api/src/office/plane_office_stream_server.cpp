#include "naim/api/office/plane_office_stream_server.h"

#include "naim/api/office/socket_office_stream_sink.h"
#include "naim/control/office/plane_office_stream.h"
#include "naim/control/office/plane_office_transport.h"
#include "naim/http/controller_network_manager.h"

namespace naim::controller {

void PlaneOfficeStreamServer::Serve(naim::platform::SocketHandle client_fd,
                                    const std::string& db_path,
                                    const ControllerNodeNames& nodes,
                                    const std::string& plane_name, std::int64_t after) {
  SocketOfficeStreamSink sink(client_fd);
  if (sink.Start()) {
    PlaneOfficeTransport transport(db_path, plane_name, nodes);
    PlaneOfficeStream().Run(transport, sink, after);
  }
  ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
}

}  // namespace naim::controller

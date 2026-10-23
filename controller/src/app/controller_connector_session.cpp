#include "app/controller_connector_session.h"
#include <iostream>
#include <nlohmann/json.hpp>

namespace naim::controller {

ProxyAsyncSession::ProxyAsyncSession(tcp::socket socket, MessageHandler on_message, ErrorHandler on_error)
  : Session(std::move(socket), std::move(on_message), std::move(on_error)){

}

void ProxyAsyncSession::Start(const tcp::resolver::results_type &endpoints) {
  auto ep = *endpoints.begin();
  std::string host_header = ep.endpoint().address().to_string() + ":" + std::to_string(ep.endpoint().port());

  // Capture the owner's error handler so a failed connect or handshake is
  // reported back — this is what triggers ControllerConnectorService::Reconnect.
  ErrorHandler err = on_error();

  boost::beast::get_lowest_layer(ws_).async_connect(
    endpoints,
    [host_header, self = std::static_pointer_cast<ProxyAsyncSession>( shared_from_this()), err](boost::system::error_code ec, auto) {
      if (ec) {
        // Report the connect failure so the owner can reconnect.
        err(ec, self->weak_from_this());
        return;
      }

      self->ws_.async_handshake(
        host_header, "/",
        [self, err](boost::system::error_code ec) {
          if (ec) {
            std::cerr << "ProxyAsyncSession handshake error " << ec.what() << std::endl;
            // Report the handshake failure so the owner can reconnect.
            err(ec, self->weak_from_this());
            return;
          }

          self->DoRead();
        }
        );
    }
    );
}

} // namespace naim::controller
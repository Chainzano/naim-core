#include <boost/beast/core/bind_handler.hpp>
#include <connector_session.h>

namespace naim {
namespace connector_server {

ConnectorSession::ConnectorSession(tcp::socket socket,
                 MessageHandler on_message,
                 ErrorHandler on_error)
  :Session(std::move(socket), std::move(on_message), std::move(on_error)) {}



const std::string &ConnectorSession::NodeMame() const
{
  return node_name_;
}

void ConnectorSession::SetNodeName(const std::string &new_node_name)
{
  node_name_ = new_node_name;
}

void ConnectorSession::Start() {
  ws_.async_accept(
    boost::beast::bind_front_handler(&ConnectorSession::OnAccept,
                                     std::static_pointer_cast<ConnectorSession>(shared_from_this()))
    );
}

void ConnectorSession::OnAccept(boost::beast::error_code ec) {
  if (ec) {
    on_error()(ec, weak_from_this());
    return;
  }

  DoRead();
}

}

}
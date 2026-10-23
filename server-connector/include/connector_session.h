#pragma once
#include <naim/runtime/connector_session.h>

using boost::asio::ip::tcp;

namespace naim {
namespace connector_server {

class ConnectorProxyServer;

class ConnectorSession : public Session {
public:
  explicit ConnectorSession(tcp::socket socket,
                             MessageHandler on_message,
                             ErrorHandler on_error);

  const std::string& NodeMame() const;
  void SetNodeName(const std::string &new_node_name);
  void Start();

private:

  void OnAccept(boost::beast::error_code ec);

  std::string node_name_;
};

}
}

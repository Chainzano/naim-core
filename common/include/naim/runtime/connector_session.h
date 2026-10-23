#pragma once


#include <boost/asio.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket/stream.hpp>
#include <deque>
#include <mutex>
#include <nlohmann/json_fwd.hpp>

using boost::asio::ip::tcp;

namespace naim {

class ConnectorProxyServer;

class Session : public std::enable_shared_from_this<Session> {
public:
  using MessageHandler = std::function<void(const nlohmann::json & data, const std::weak_ptr<Session>& sender)>;
  using ErrorHandler = std::function<void(const boost::system::error_code &, const std::weak_ptr<Session>& sender)>;

  explicit Session(tcp::socket socket,
                   MessageHandler on_message,
                   ErrorHandler on_error);
  virtual ~Session();

  void PlanToWrite(const nlohmann::json &data);
  void PlanToWrite(const std::string &data, const std::string& type);

  void SendStatusResponse(boost::beast::http::status status);


protected:
  ErrorHandler on_error() const;

  void DoRead();
  void OnRead(boost::beast::error_code ec, std::size_t bytes_transferred);
  void DoWrite();
  void OnWrite(boost::beast::error_code ec, std::size_t bytes_transferred);

  boost::beast::websocket::stream<boost::beast::tcp_stream> ws_;

private:

  boost::beast::flat_buffer readBuffer_;
  // Guards write_queue_ only. PlanToWrite is called from non-io threads
  // (node status loops) while the io thread drains the queue; the Beast
  // stream itself is only ever driven from the io thread (see DoWrite).
  std::mutex write_mutex_;
  std::deque<std::string> write_queue_;

  MessageHandler on_message_;
  ErrorHandler on_error_;
};

}

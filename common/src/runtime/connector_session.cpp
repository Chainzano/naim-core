#include <naim/runtime/connector_session.h>
#include <boost/beast/http.hpp>
#include <boost/beast/core.hpp>
#include <boost/asio/buffer.hpp>
#include <cstring>
#include <iostream>
#include <nlohmann/json.hpp>

namespace naim {

Session::Session(tcp::socket socket,
                 MessageHandler on_message,
                 ErrorHandler on_error)
  :ws_(std::move(socket)),
  on_message_(std::move(on_message)),
  on_error_(std::move(on_error)) {}

Session::~Session() {
  // Deliberately no blocking websocket close handshake here. The last
  // shared_ptr to a session is commonly released from inside a pending
  // asio op handler during io_context destruction, when the peer's
  // io_context may no longer be pumped; a synchronous ws_.close() would
  // wait forever for a close frame that is never echoed (observed:
  // connector_delegation_integration teardown hung in poll()). The peer
  // detects the disconnect through the TCP close on its pending read;
  // RFC 6455 permits abortive close. The ws_ member's own destructor
  // closes the socket fd non-blockingly.
}

void Session::DoRead() {

  ws_.async_read(
    readBuffer_,
    boost::beast::bind_front_handler(&Session::OnRead, shared_from_this())
    );
}

void Session::OnRead(boost::beast::error_code ec,
                     std::size_t /*bytes_transferred*/) {

  if (ec) {
    on_error_(ec, weak_from_this());
    return;
  }

  try {
    std::string raw_data = boost::beast::buffers_to_string(readBuffer_.data());
    auto json_msg = nlohmann::json::parse(raw_data);

    on_message_(json_msg, weak_from_this());
  } catch (const std::exception& e) {
    std::cerr << "Failed to parse JSON packet: " << e.what() << "\n";
  }

  readBuffer_.consume(readBuffer_.size());
  DoRead();
}

void Session::OnWrite(boost::beast::error_code ec, std::size_t /*bytes_transferred*/)
{

  if (ec) {
    on_error_(ec, weak_from_this());
    return;
  }

  DoWrite();
}

Session::ErrorHandler Session::on_error() const
{
  return on_error_;
}

void Session::DoWrite() {
  std::shared_ptr<std::string> payload;
  {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (write_queue_.empty()) return;
    payload = std::make_shared<std::string>(std::move(write_queue_.front()));
    write_queue_.pop_front();
  }

  // The payload is captured so the buffer stays valid until completion.
  ws_.async_write(
    boost::asio::buffer(*payload),
    [this, payload, self = shared_from_this()](boost::beast::error_code ec,
                                               std::size_t bytes_transferred) {
      OnWrite(ec, bytes_transferred);
    });
}

// 1. Send an HTTP status response back to the client (without body)
void Session::SendStatusResponse(boost::beast::http::status status) {

  nlohmann::json payloand;
  payloand["type"] = "RequestStatus";
  payloand["status"] = status;


  PlanToWrite(payloand);
}

void Session::PlanToWrite(const nlohmann::json &data) {

  std::string payload = data.dump();
  bool start_write = false;
  {
    std::lock_guard<std::mutex> lock(write_mutex_);
    if (ws_.is_open()) {
      const bool idle = write_queue_.empty();
      write_queue_.push_back(std::move(payload));
      start_write = idle;
    }
  }

  // The queue may be filled from a non-io thread (node status loops), but
  // the websocket stream must only be driven from the io thread: post the
  // write initiation onto the socket's executor so it runs alongside
  // DoRead/OnRead. DoWrite is a no-op if the queue was drained meanwhile.
  if (start_write) {
    boost::asio::post(
      ws_.get_executor(),
      [self = shared_from_this()] { self->DoWrite(); });
  }
}

void Session::PlanToWrite(const std::string &data, const std::string &type) {
  auto jsonData = nlohmann::json::object();
  jsonData["type"] = type;
  jsonData["payload"] = data;

  PlanToWrite(jsonData);
}

}
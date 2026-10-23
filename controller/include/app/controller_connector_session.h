#pragma once
#include <naim/runtime/connector_session.h>

namespace naim::controller {

// Fully asynchronous duplex session with thread-safe send queue
class ProxyAsyncSession : public Session {
public:

  ProxyAsyncSession(tcp::socket socket ,
                    MessageHandler on_message,
                    ErrorHandler on_error);


  // Session interface
  void Start(const tcp::resolver::results_type& endpoints);

};
}
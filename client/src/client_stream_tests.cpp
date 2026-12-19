#include <httplib.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "naim/client/client.h"
#include "naim/client/client_request_error.h"
#include "naim/client/client_transport_error.h"

namespace {

using namespace std::chrono_literals;
using naim::client::Client;
using naim::client::ClientCredentials;
using naim::client::ClientOptions;
using naim::client::ClientTransportError;
using naim::client::ServerEvent;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("client_stream_tests: " + message);
  }
}

// An HTTP server on 127.0.0.1 for one answer. As the controller, it ends a
// stream by the end of the connection.
class Server final {
 public:
  explicit Server(const httplib::Server::Handler& answer) {
    const auto handler = [this, answer](const httplib::Request& request,
                                        httplib::Response& response) {
      {
        const std::lock_guard lock(mutex_);
        last_ = request;
      }
      answer(request, response);
    };
    server_.Get(".*", handler);
    server_.Post(".*", handler);
    // Close the connection after the answer.
    server_.set_keep_alive_max_count(1);
    port_ = server_.bind_to_any_port("127.0.0.1");
    thread_ = std::thread([this] { server_.listen_after_bind(); });
    server_.wait_until_ready();
  }
  ~Server() {
    stopping = true;
    server_.stop();
    thread_.join();
  }
  Client Connect(ClientOptions options = {}) const {
    return Client("http://127.0.0.1:" + std::to_string(port_),
                  ClientCredentials::AccessKey("secret"), std::move(options));
  }

  httplib::Request Last() {
    const std::lock_guard lock(mutex_);
    return last_;
  }

  std::atomic<bool> stopping = false;

 private:
  std::mutex mutex_;
  httplib::Request last_;
  httplib::Server server_;
  int port_ = 0;
  std::thread thread_;
};

class Events final : public naim::client::EventHandler {
 public:
  bool OnEvent(const ServerEvent& event) override {
    all.push_back(event.data);
    return on_event(event);
  }
  bool KeepWaiting() override { return keep_waiting(); }

  std::vector<std::string> all;
  std::function<bool(const ServerEvent&)> on_event = [](const ServerEvent&) { return true; };
  std::function<bool()> keep_waiting = [] { return true; };
};

void SendStream(httplib::Response& response, std::function<void(httplib::DataSink&)> send) {
  response.set_content_provider("text/event-stream",
                                [send = std::move(send)](std::size_t, httplib::DataSink& sink) {
                                  send(sink);
                                  sink.done();
                                  return true;
                                });
}

// Sends one event and then nothing, until the client or the test ends.
void SendThenWait(const std::atomic<Server*>& server, httplib::Response& response,
                  const std::string& event = "data: 1\n\n") {
  SendStream(response, [&server, event](httplib::DataSink& sink) {
    sink.os << event << std::flush;
    const auto end = std::chrono::steady_clock::now() + 20s;
    while (!server.load()->stopping && sink.is_writable() &&
           std::chrono::steady_clock::now() < end) {
      std::this_thread::sleep_for(5ms);
    }
  });
}

naim::client::ClientRequest Chat() {
  return {.operation = "chat.stream",
          .arguments = {{"id", "plane"}},
          .body = nlohmann::json{{"messages", nlohmann::json::array()}},
          .subject_id = "alice"};
}

void TestEvents() {
  std::promise<void> first;
  const auto received = first.get_future().share();
  std::atomic<bool> waited = false;
  Server server([&](const httplib::Request&, httplib::Response& response) {
    SendStream(response, [&](httplib::DataSink& sink) {
      sink.os << "event: delta\ndata: 1\n\ndata: [DO" << std::flush;
      // The client must give an event before the end of the stream.
      waited = received.wait_for(10s) == std::future_status::ready;
      sink.os << "NE]\n\n" << std::flush;
    });
  });
  Events events;
  events.on_event = [&](const ServerEvent& event) {
    if (event.name == "delta") {
      first.set_value();
    }
    return true;
  };
  const auto response = server.Connect().Stream(Chat(), events);
  Expect(response.status == 200 && response.body.empty(), "a stream gives another answer");
  Expect(events.all == std::vector<std::string>{"1", "[DONE]"}, "the events are not complete");
  Expect(waited, "the client keeps an event until a later part comes");
  const auto request = server.Last();
  Expect(request.method == "POST" &&
             request.path == "/api/v1/planes/plane/interaction/chat/completions/stream" &&
             request.get_header_value("Accept").starts_with("text/event-stream") &&
             request.get_header_value("Authorization").ends_with("secret") &&
             request.get_header_value("X-Naim-Subject-Id") == "alice",
         "the request of a stream is wrong");
}

void ExpectLost(const Server& server, const naim::client::ClientRequest& request,
                const std::size_t count, const std::string& message) {
  Events events;
  try {
    server.Connect().Stream(request, events);
  } catch (const ClientTransportError& error) {
    Expect(std::string(error.what()).contains("before its last event") &&
               events.all.size() == count,
           "another error: " + message);
    return;
  }
  Expect(false, message);
}

// The end of the connection is the end of the stream only after the last event.
void TestLostStream() {
  const auto send = [](const std::string& text) {
    return [text](const httplib::Request&, httplib::Response& response) {
      SendStream(response, [text](httplib::DataSink& sink) { sink.os << text << std::flush; });
    };
  };
  Server open(send("data: 1\n\n"));
  ExpectLost(open, Chat(), 1, "a chat without its last event is complete");
  ExpectLost(open, {.operation = "events.stream"}, 1, "a stream without an end is complete");
  Server broken(send("data: 1\n\ndata: [DONE]"));
  ExpectLost(broken, Chat(), 1, "a stream that ends in an event is complete");

  // The controller saves the chat after the last event.
  std::atomic<bool> saved = false;
  Server saving([&](const httplib::Request&, httplib::Response& response) {
    SendStream(response, [&](httplib::DataSink& sink) {
      sink.os << "data: [DONE]\n\n" << std::flush;
      std::this_thread::sleep_for(500ms);
      saved = true;
    });
  });
  Events events;
  saving.Connect({.stream_idle_timeout = 100ms}).Stream(Chat(), events);
  Expect(saved && events.all.size() == 1, "the client does not wait for the end of the connection");

  std::atomic<Server*> at = nullptr;
  Server waiting([&](const httplib::Request&, httplib::Response& response) {
    SendThenWait(at, response, "data: [DONE]\n\n");
  });
  at = &waiting;
  const auto start = std::chrono::steady_clock::now();
  waiting.Connect().Stream(Chat(), events);
  Expect(std::chrono::steady_clock::now() - start < 15s, "a complete stream has no time limit");

  Server failed(send("event: office.error\ndata: {}\n\ndata: 2\n\n"));
  Events office;
  failed.Connect().Stream({.operation = "office.stream", .arguments = {{"id", "plane"}}}, office);
  Expect(office.all == std::vector<std::string>{"{}"}, "events come after the last event");
}

void TestOtherAnswers() {
  Server refusing([](const httplib::Request&, httplib::Response& response) {
    response.status = 403;
    response.set_content(R"({"status":"error"})", "application/json");
  });
  Events events;
  const auto refused = refusing.Connect().Stream({.operation = "events.stream"}, events);
  Expect(refused.status == 403 && refused.Json().at("status") == "error" && events.all.empty(),
         "a refusal is not in the answer");

  // Only a successful answer is a stream.
  Server failing([](const httplib::Request&, httplib::Response& response) {
    response.status = 500;
    response.set_content("data: 1\n\n", "text/event-stream");
  });
  const auto failed = failing.Connect().Stream({.operation = "events.stream"}, events);
  Expect(failed.status == 500 && failed.body == "data: 1\n\n" && events.all.empty(),
         "an error is a stream of events");

  Server moved([](const httplib::Request&, httplib::Response& response) {
    response.set_redirect("http://127.0.0.1:1/");
  });
  try {
    moved.Connect().Stream({.operation = "events.stream"}, events);
    Expect(false, "the client follows a redirect");
  } catch (const ClientTransportError& error) {
    Expect(std::string(error.what()).contains("redirect"), "another error for a redirect");
  }
}

// The handler ends the stream: no error, and the client does not wait.
void TestEnd() {
  std::atomic<Server*> at = nullptr;
  Server server([&](const httplib::Request&, httplib::Response& response) {
    SendThenWait(at, response);
  });
  at = &server;

  Events after_event;
  after_event.on_event = [](const ServerEvent&) { return false; };
  Expect(server.Connect().Stream({.operation = "events.stream"}, after_event).status == 200,
         "the end by an event is an error");

  Events while_waiting;
  while_waiting.keep_waiting = [&] { return while_waiting.all.empty(); };
  Events before_answer;
  before_answer.keep_waiting = [] { return false; };
  Expect(server.Connect().Stream({.operation = "events.stream"}, before_answer).status == 0,
         "an end before the answer has a status");

  const auto start = std::chrono::steady_clock::now();
  server.Connect().Stream({.operation = "events.stream"}, while_waiting);
  Expect(while_waiting.all.size() == 1 && std::chrono::steady_clock::now() - start < 8s,
         "the client waits for the next event after the end");

  for (const bool in_event : {true, false}) {
    Events failing;
    bool failed = false;
    const auto fail = [&] {
      Expect(!failed, "the client calls the handler after its exception");
      if (!failing.all.empty()) {
        failed = true;
        throw std::domain_error("the handler");
      }
      return true;
    };
    failing.on_event = [&](const ServerEvent&) { return !in_event || fail(); };
    failing.keep_waiting = [&] { return fail(); };
    try {
      server.Connect().Stream({.operation = "events.stream"}, failing);
      Expect(false, "an exception of the handler is lost");
    } catch (const std::domain_error&) {
    }
  }
}

void TestLimits() {
  std::atomic<Server*> at = nullptr;
  Server silent([&](const httplib::Request&, httplib::Response& response) {
    SendThenWait(at, response);
  });
  at = &silent;
  Events events;
  try {
    silent.Connect({.stream_idle_timeout = 200ms}).Stream({.operation = "events.stream"}, events);
    Expect(false, "a silent stream has no time limit");
  } catch (const ClientTransportError& error) {
    Expect(std::string(error.what()).contains("time limit"), "another error for a silent stream");
  }

  // Comments keep the stream open. The limit of a complete request is not for
  // a stream.
  Server slow([](const httplib::Request&, httplib::Response& response) {
    SendStream(response, [](httplib::DataSink& sink) {
      for (int part = 0; part < 30; ++part) {
        sink.os << ": wait\n\n" << std::flush;
        std::this_thread::sleep_for(100ms);
      }
      sink.os << "data: [DONE]\n\n" << std::flush;
    });
  });
  Events kept;
  slow.Connect({.timeout = 1000ms, .stream_idle_timeout = 2000ms})
      .Stream(Chat(), kept);
  Expect(kept.all == std::vector<std::string>{"[DONE]"}, "a slow stream ends too early");

  // The handler is slow, the controller is not.
  Server quick([](const httplib::Request&, httplib::Response& response) {
    SendStream(response, [](httplib::DataSink& sink) {
      sink.os << "data: 1\n\n" << std::flush;
      std::this_thread::sleep_for(100ms);
      sink.os << "data: [DONE]\n\n" << std::flush;
    });
  });
  Events busy;
  busy.on_event = [](const ServerEvent&) {
    std::this_thread::sleep_for(2500ms);
    return true;
  };
  quick.Connect({.stream_idle_timeout = 2000ms}).Stream(Chat(), busy);
  Expect(busy.all.size() == 2, "the time of the handler is a silence of the controller");

  Server large([](const httplib::Request&, httplib::Response& response) {
    SendStream(response, [](httplib::DataSink& sink) {
      sink.os << "data: " << std::string(100, 'x') << "\n\n" << std::flush;
    });
  });
  try {
    large.Connect({.max_response_bytes = 50}).Stream({.operation = "events.stream"}, kept);
    Expect(false, "a large event has no limit");
  } catch (const ClientTransportError& error) {
    Expect(std::string(error.what()).contains("larger than the limit"),
           "another error for a large event");
  }
}

void TestWrongOperation() {
  const Client client("http://127.0.0.1:1", ClientCredentials::AccessKey("secret"));
  Events events;
  try {
    client.Stream({.operation = "planes.list"}, events);
    Expect(false, "an operation without a stream is accepted");
  } catch (const naim::client::ClientRequestError&) {
  }
}

}  // namespace

int client_stream_tests() {
  TestEvents();
  TestLostStream();
  TestOtherAnswers();
  TestEnd();
  TestLimits();
  TestWrongOperation();
  return 0;
}

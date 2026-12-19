#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "naim/client/client_transport_error.h"
#include "naim/client/event_stream_parser.h"
#include "naim/control/interaction/interaction_sse_frame_builder.h"
#include "naim/http/controller_network_manager.h"

namespace {

using naim::client::ClientTransportError;
using naim::client::EventStreamParser;
using naim::client::ServerEvent;

// id, name, data
using Event = std::tuple<std::string, std::string, std::string>;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("event_stream_parser_tests: " + message);
  }
}

class Events final : public naim::client::EventHandler {
 public:
  explicit Events(std::optional<std::size_t> last = std::nullopt) : last_(last) {}
  bool OnEvent(const ServerEvent& event) override {
    all.emplace_back(event.id, event.name, event.data);
    return all.size() != last_;
  }

  std::vector<Event> all;

 private:
  std::optional<std::size_t> last_;
};

// Gives the bytes in parts of each size.
void ExpectEvents(const std::string& bytes, const std::vector<Event>& expected,
                  const std::string& message) {
  for (std::size_t size = 1; size <= bytes.size(); ++size) {
    Events events;
    EventStreamParser parser(events, 1024);
    for (std::size_t at = 0; at < bytes.size(); at += size) {
      Expect(parser.Read(std::string_view(bytes).substr(at, size)), "the parser ends the stream");
    }
    Expect(events.all == expected, message + " (parts of " + std::to_string(size) + " bytes)");
  }
}

void TestFormat() {
  ExpectEvents("event: delta\ndata: {\"a\":1}\n\ndata: [DONE]\n\n",
               {{"", "delta", "{\"a\":1}"}, {"", "message", "[DONE]"}}, "two events");
  ExpectEvents("id: 7\r\nevent: a\r\ndata: 1\r\n\r\ndata: 2\r\n\r\n",
               {{"7", "a", "1"}, {"7", "message", "2"}}, "lines with CR LF; the id stays");
  ExpectEvents("data: 1\r\rdata: 2\r\r", {{"", "message", "1"}, {"", "message", "2"}},
               "lines with CR");
  ExpectEvents("data: first\ndata:second\ndata:  third\ndata\n\n",
               {{"", "message", "first\nsecond\n third\n"}}, "data of more than one line");
  ExpectEvents("\xEF\xBB\xBF" "data: \xD0\xBF\xD1\x80\n\n", {{"", "message", "\xD0\xBF\xD1\x80"}},
               "a byte order mark and text that is not ASCII");
  ExpectEvents(": keep-alive\n\nevent: none\n\nretry: 10\nother: x\ndata: 1\n\n",
               {{"", "message", "1"}}, "a comment, an event without data and other fields");
  ExpectEvents(std::string("id: 1\nid: a\0b\ndata: 1\n\nid\ndata: 2\n\n", 35),
               {{"1", "message", "1"}, {"", "message", "2"}}, "a wrong id and an empty id");
  ExpectEvents("data: 1\n\ndata: not complete\n", {{"", "message", "1"}},
               "an event without its end");
}

void TestComplete() {
  for (const auto& [bytes, complete] : std::vector<std::pair<std::string, bool>>{
           {"", true},
           {"id: 1\ndata: 1\n\n", true},
           {"data: 1\n\n: wait\n", true},
           {"data: 1", false},
           {"data: 1\n", false},
           {"data: 1\n\nevent: a\n", false},
           {"data: 1\n\nid: 2\n", false},
           {"id: 2\n: wait\n", false}}) {
    Events events;
    EventStreamParser parser(events, 1024);
    parser.Read(bytes);
    Expect(parser.Complete() == complete, "wrong answer for the end after: " + bytes);
  }
}

void TestEnd() {
  Events events(2);
  EventStreamParser parser(events, 1024);
  Expect(!parser.Read("data: 1\n\ndata: 2\n\ndata: 3\n\n") && events.all.size() == 2,
         "the handler does not end the stream");
}

void TestLimit() {
  const auto read = [](const std::string& bytes, const std::size_t part) {
    Events events;
    EventStreamParser parser(events, 16);
    try {
      for (std::size_t at = 0; at < bytes.size(); at += part) {
        parser.Read(std::string_view(bytes).substr(at, part));
      }
    } catch (const ClientTransportError&) {
      return false;
    }
    return true;
  };
  std::string many;
  for (int event = 0; event < 20; ++event) {
    many += "data: 12345678\n\n";
  }
  for (const std::size_t part : {std::size_t{1}, std::size_t{1000}}) {
    Expect(read(many, part), "the limit is for the stream and not for one event");
    Expect(!read("data: 12345678901234567890", part), "a long line has no limit");
    Expect(!read("data: 12345678\ndata: 12345678\n\n", part), "many lines have no limit");
  }
}

// The events that the controller writes.
void TestControllerFrames() {
  std::array<int, 2> sockets{};
  Expect(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets.data()) == 0, "no sockets");
  using naim::controller::ControllerNetworkManager;
  const bool sent =
      ControllerNetworkManager::SendSseCommentFrame(sockets[0], " keep-alive") &&
      ControllerNetworkManager::SendSseEventFrame(sockets[0], 41, "plane", "{\n  \"a\": 1\n}");
  close(sockets[0]);
  std::string bytes;
  std::array<char, 256> part{};
  for (ssize_t size = 0; (size = read(sockets[1], part.data(), part.size())) > 0;) {
    bytes.append(part.data(), static_cast<std::size_t>(size));
  }
  close(sockets[1]);
  const naim::controller::InteractionSseFrameBuilder frames;
  bytes += frames.BuildEventFrame("delta", {{"text", "a\nb"}}) + frames.BuildDoneFrame();
  Expect(sent, "the controller does not send its events");
  ExpectEvents(bytes,
               {{"41", "plane", "{\n  \"a\": 1\n}"},
                {"41", "delta", R"({"text":"a\nb"})"},
                {"41", "message", "[DONE]"}},
               "the events of the controller");
}

}  // namespace

int event_stream_parser_tests() {
  TestFormat();
  TestComplete();
  TestEnd();
  TestLimit();
  TestControllerFrames();
  return 0;
}

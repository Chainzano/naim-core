#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "naim/client/client_request_error.h"
#include "naim/client/controller_address.h"
#include "naim/client/request_builder.h"

namespace {

using naim::client::ClientRequest;
using naim::client::ClientRequestError;
using naim::client::ControllerAddress;
using naim::client::RequestBuilder;
using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void ExpectRefused(const ClientRequest& request, const std::string& reason) {
  std::string text;
  try {
    const auto call = RequestBuilder::Build(request);
    text = "the client takes " + call.method + " " + call.target;
  } catch (const ClientRequestError& error) {
    text = error.what();
  }
  Expect(text.contains(reason), "expected: " + reason + ", but: " + text);
}

void TestRequests() {
  const auto start =
      RequestBuilder::Build({.operation = "planes.start", .arguments = {{"id", "my-plane"}}});
  Expect(start.method == "POST" && start.target == "/api/v1/planes/my-plane/start" && !start.body,
         "wrong request: " + start.method + " " + start.target);

  const auto account = RequestBuilder::Build(
      {.operation = "keys.conversations.delete",
       .arguments = {{"id", "a"}, {"account_id", "service_account:sa 1/%"}},
       .body = json{{"expected_sessions", 2}}});
  Expect(account.target == "/api/v1/planes/a/service-conversations/service_account:sa%201%2F%25" &&
             account.body == R"({"expected_sessions":2})",
         "wrong request: " + account.target);

  // The server takes a list here.
  const auto executors = RequestBuilder::Build(
      {.operation = "delegation.executors.set", .body = json::array({1, 2})});
  Expect(executors.body == "[1,2]", "wrong body of a list");
  const auto approval = RequestBuilder::Build({.operation = "skills.version.approve",
                                               .arguments = {{"id", "a"}, {"version", "1"}},
                                               .body = json{{"plane", "b"}}});
  Expect(approval.body == R"({"plane":"b"})", "wrong optional body");
  Expect(!RequestBuilder::Build({.operation = "nodes.revoke", .arguments = {{"id", "a"}}}).body,
         "a body that is not necessary");

  const auto events = RequestBuilder::Build(
      {.operation = "events.list",
       .query = {{"plane", "a&limit=5"}, {"worker", "\xC3\xBC +#"}, {"node", ""}}});
  Expect(events.target == "/api/v1/events?plane=a%26limit%3D5&worker=%C3%BC%20%2B%23&node=",
         "wrong query: " + events.target);
}

void TestForwardedRequests() {
  const auto forward = [](const std::string& method, const std::string& path) {
    return ClientRequest{.operation = "office.forward",
                         .arguments = {{"id", "a"}, {"path", path}},
                         .method = method};
  };
  const auto deep = RequestBuilder::Build(forward("PATCH", "goals/1 2/steps"));
  Expect(deep.method == "PATCH" && deep.target == "/api/v1/planes/a/office/goals/1%202/steps",
         "wrong forwarded request: " + deep.target);
  Expect(RequestBuilder::Build(forward("GET", "")).target == "/api/v1/planes/a/office",
         "wrong path without a rest");

  // The office defines its query.
  auto list = forward("GET", "goals");
  list.query = {{"limit", "5"}};
  Expect(RequestBuilder::Build(list).target == "/api/v1/planes/a/office/goals?limit=5",
         "wrong query of a forwarded request");

  ExpectRefused(forward("", "goals"), "the method must be");
  ExpectRefused(forward("GET /x", "goals"), "the method must be");
  for (const auto* path : {"../start", "goals/..", "goals//x", "/goals", "goals/", "."}) {
    ExpectRefused(forward("GET", path), "is not a part of a path");
  }
  // This path is the operation office.stream.
  ExpectRefused(forward("GET", "stream"), "another route");
}

void TestWrongRequests() {
  ExpectRefused({.operation = "planes.unknown"}, "Unknown operation");
  ExpectRefused({.operation = "events.list", .query = {{"plain", "a"}}},
                "the query has no field 'plain'");
  ExpectRefused({.operation = "bundles.preview", .query = {{"node", "a"}}},
                "the query field 'bundle' is missing");
  ExpectRefused({.operation = "planes.start"}, "the argument 'id' is missing");
  ExpectRefused({.operation = "planes.start", .arguments = {{"id", ""}}}, "a part of a path");
  ExpectRefused({.operation = "planes.start", .arguments = {{"id", ".."}}}, "a part of a path");
  ExpectRefused({.operation = "planes.start", .arguments = {{"id", "a"}, {"node", "b"}}},
                "the path has no argument 'node'");
  ExpectRefused({.operation = "planes.start", .arguments = {{"id", "a"}}, .method = "GET"},
                "a fixed method");

  const auto update = [](const std::string& operation, std::optional<json> body) {
    return ClientRequest{
        .operation = operation, .arguments = {{"id", "a"}}, .body = std::move(body)};
  };
  ExpectRefused(update("planes.update", std::nullopt), "no field 'patch'");
  ExpectRefused(update("planes.update", json::array({1})), "no field 'patch'");
  ExpectRefused(update("planes.update", json{{"plane", 2}}), "no field 'patch'");
  ExpectRefused(update("planes.update", json{{"patch", "\xff"}}), "not UTF-8");
  ExpectRefused(update("training.draft.update", json::object()), "no field 'revision'");
  ExpectRefused(update("planes.get", json::object()), "a GET request has no body");
}

void TestSubject() {
  const auto memory = [](std::optional<std::string> subject) {
    return ClientRequest{.operation = "chat.memory.list",
                         .arguments = {{"id", "a"}},
                         .subject_id = std::move(subject)};
  };
  Expect(!RequestBuilder::Build(memory(std::nullopt)).subject_id, "a request has a subject");
  for (const auto& subject :
       std::vector<std::string>{"alice", "Alice B", "\xD0\x90", std::string(256, 'a')}) {
    Expect(RequestBuilder::Build(memory(subject)).subject_id == subject, "wrong subject");
  }
  for (const auto& subject : std::vector<std::string>{
           "", " a", "a ", "a\r\nCookie: b", "a\tb", "a\x7f", std::string(257, 'a')}) {
    ExpectRefused(memory(subject), "the subject must have");
  }
}

void TestAddresses() {
  for (const auto& [address, url] :
       {std::pair{"127.0.0.1:18080", "http://127.0.0.1:18080/a"},
        std::pair{"http://127.0.0.1:18080/", "http://127.0.0.1:18080/a"},
        std::pair{"https://naim.example.com", "https://naim.example.com/a"},
        std::pair{"https://naim.example.com/control//", "https://naim.example.com/control/a"},
        std::pair{"https.example.com", "http://https.example.com/a"},
        std::pair{"http://[::1]:18080", "http://[::1]:18080/a"}}) {
    const auto found = ControllerAddress(address).Url("/a");
    Expect(found == url, std::string(address) + " gives " + found);
  }
  for (const std::string address :
       {"", "http://", "https:/naim.example.com", "http:/user:secret@host",
        "https//naim.example.com", "HTTPS//naim.example.com", "https.//naim.example.com",
        "http/naim.example.com", "https//user:secret@host", "https", "http://https:443/a",
        "ftp://host", "file:///etc/passwd", "http://host?a=b", "http://host#a", "http://host:port",
        "http://host:99999", "http://ho st", "http://host/a\r\nX: y", "http://user:secret@host",
        "user:secret@host"}) {
    std::string text;
    try {
      text = "it is accepted as " + ControllerAddress(address).Url("");
    } catch (const ClientRequestError& error) {
      Expect(!std::string(error.what()).contains("secret"), "the error text has the password");
    }
    Expect(text.empty(), "wrong address " + address + ": " + text);
  }
  bool refused = false;
  try {
    const ControllerAddress cut(std::string("http://host") + '\0' + ".example.com");
  } catch (const ClientRequestError&) {
    refused = true;
  }
  Expect(refused, "an address with a zero byte is accepted");
}

}  // namespace

int client_request_builder_tests() {
  TestRequests();
  TestForwardedRequests();
  TestWrongRequests();
  TestSubject();
  TestAddresses();
  return 0;
}

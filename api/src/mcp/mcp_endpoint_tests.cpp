#include "naim/api/mcp/mcp_endpoint.h"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "default_settings.h"
#include "naim/api/mcp/mcp_request_limit.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/state/sqlite_store.h"

namespace {

using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::McpDispatch;
using naim::controller::McpEndpoint;
using naim::controller::RoutedRequest;
using Json = nlohmann::json;

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("mcp_endpoint_tests: " + message);
  }
}

// An endpoint with an access key that can read models.
class Fixture final {
 public:
  Fixture() {
    std::filesystem::create_directories(folder_);
    settings_.sign_in.origin = "https://naim.example";
    settings_.mcp.allowed_hosts = "Internal.Example, 10.0.0.5:18080";
    settings_.mcp.allowed_origins = "https://app.example/";
    naim::ControllerStore store(database_);
    store.Initialize();
    const auto owner = store.CreateBootstrapAdmin("owner").id;
    for (int key = 0; key < 6; ++key) {
      keys_.push_back(naim::controller::McpKeys(database_).Issue(
          owner, {{"name", "reader"},
                  {"model", "any"},
                  {"permissions", {{"models", {{"read", true}}}}}}));
    }
    endpoint_ = std::make_unique<McpEndpoint>(database_, settings_);
  }
  ~Fixture() {
    std::filesystem::remove_all(folder_);
  }

  HttpRequest Request(const Json& message) const {
    HttpRequest request;
    request.method = "POST";
    request.path = "/mcp";
    request.headers = {{"host", "naim.example"},
                       {"authorization", "Bearer " + keys_.at(0).at("secret").get<std::string>()},
                       {"content-type", "application/json"},
                       {"accept", "application/json, text/event-stream"}};
    request.body = message.dump();
    return request;
  }
  HttpRequest Ping() const {
    return Request({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "ping"}});
  }
  // The request with another key of the fixture.
  HttpRequest As(const std::size_t key, HttpRequest request) const {
    request.headers["authorization"] = "Bearer " + Key(key).at("secret").get<std::string>();
    return request;
  }
  // A ping with another header.
  HttpRequest PingWith(const std::string& header, const std::string& value) const {
    auto request = Ping();
    request.headers[header] = value;
    return request;
  }
  HttpRequest Read(const std::string& operation) const {
    return Request({{"jsonrpc", "2.0"},
                    {"id", 1},
                    {"method", "tools/call"},
                    {"params",
                     {{"name", "naim_read"}, {"arguments", {{"operation", operation}}}}}});
  }
  HttpResponse Send(const HttpRequest& request, const McpDispatch& dispatch = {}) const {
    const auto response = endpoint_->TryHandle(RoutedRequest(request), dispatch);
    Expect(response.has_value(), "the endpoint does not answer " + request.path);
    return *response;
  }
  void Refuses(const HttpRequest& request, const int status, const std::string& code) const {
    const auto response = Send(request);
    Expect(response.status_code == status && Json::parse(response.body).value("code", "") == code,
           "expected " + code + ", got " + std::to_string(response.status_code) + " " +
               response.body);
  }
  const std::string& Database() const { return database_; }
  // The answer of the issue: "secret" and "key".
  const Json& Key(const std::size_t key) const { return keys_.at(key); }
  std::string KeyId() const { return Key(0).at("key").at("id"); }

 private:
  std::filesystem::path folder_ = std::filesystem::temp_directory_path() /
                                  ("naim-mcp-endpoint-" + std::to_string(getpid()));
  std::string database_ = (folder_ / "controller.sqlite").string();
  std::vector<Json> keys_;
  naim::controller::ControlNodeSettings settings_;
  std::unique_ptr<McpEndpoint> endpoint_;
};

void TestAddresses(const Fixture& fixture) {
  for (const auto* host : {"naim.example", "Naim.Example:443", "localhost:18080", "127.0.0.1",
                           "[::1]:18080", "internal.example", "10.0.0.5"}) {
    Expect(fixture.Send(fixture.PingWith("host", host)).status_code == 200,
           std::string("refused the host ") + host);
  }
  fixture.Refuses(fixture.PingWith("host", "other.example"), 403, "host_forbidden");
  // A proxy header is not the address of the request.
  auto forwarded = fixture.PingWith("host", "other.example");
  forwarded.headers["x-forwarded-host"] = "naim.example";
  fixture.Refuses(forwarded, 403, "host_forbidden");
  fixture.Refuses(fixture.PingWith("host", "a/b"), 400, "invalid_host");
  auto no_host = fixture.Ping();
  no_host.headers.erase("host");
  fixture.Refuses(no_host, 400, "invalid_host");

  for (const auto* origin : {"https://app.example", "https://naim.example"}) {
    Expect(fixture.Send(fixture.PingWith("origin", origin)).status_code == 200,
           std::string("refused the origin ") + origin);
  }
  for (const auto* origin : {"https://other.example", "http://naim.example", "null", ""}) {
    fixture.Refuses(fixture.PingWith("origin", origin), 403, "origin_forbidden");
  }
  auto query = fixture.Ping();
  query.query_params["key"] = "a";
  fixture.Refuses(query, 404, "not_found");
}

void TestKeys(const Fixture& fixture) {
  auto no_key = fixture.Ping();
  no_key.headers.erase("authorization");
  fixture.Refuses(no_key, 401, "mcp_key_required");
  for (const auto& key : {std::string("Bearer other_key"), std::string("Basic naim_key_a"),
                          "Bearer naim_key_" + std::string(300, 'a')}) {
    fixture.Refuses(fixture.PingWith("authorization", key), 401, "mcp_key_required");
  }
  const auto wrong = fixture.PingWith("authorization", "Bearer naim_mcp_wrong");
  fixture.Refuses(wrong, 401, "mcp_key_invalid");
  for (const auto& request : {no_key, wrong}) {
    Expect(fixture.Send(request).headers.at("WWW-Authenticate") == "Bearer realm=\"NAIM MCP\"",
           "no WWW-Authenticate header");
  }
}

void TestMessages(const Fixture& fixture) {
  for (const auto* method : {"GET", "DELETE", "PUT"}) {
    auto request = fixture.Ping();
    request.method = method;
    fixture.Refuses(request, 405, "method_not_allowed");
    Expect(fixture.Send(request).headers.at("Allow") == "POST", "no Allow header");
  }
  fixture.Refuses(fixture.PingWith("content-type", "text/plain"), 415, "json_required");
  Expect(fixture.Send(fixture.PingWith("content-type", "application/json; charset=utf-8"))
                 .status_code == 200,
         "refused a content type with a charset");
  fixture.Refuses(fixture.PingWith("accept", "text/html"), 406, "json_answer_only");
  auto large = fixture.Ping();
  large.body.assign(2 * 1024 * 1024 + 1, ' ');
  fixture.Refuses(large, 413, "request_too_large");
  const auto version = fixture.Send(fixture.PingWith("mcp-protocol-version", "2025\xd0"));
  Expect(version.status_code == 400 &&
             Json::parse(version.body).at("error").at("code") == -32022,
         "wrong answer to a version that is not UTF-8: " + version.body);
  for (const auto* body : {"", "{"}) {
    auto request = fixture.Ping();
    request.body = body;
    const auto response = fixture.Send(request);
    Expect(response.status_code == 400 &&
               Json::parse(response.body).at("error").at("code") == -32700,
           "wrong JSON gave " + response.body);
  }
  const auto accepted =
      fixture.Send(fixture.Request({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}));
  Expect(accepted.status_code == 202 && accepted.body.empty(), "wrong answer to a notification");
}

void TestCalls(const Fixture& fixture) {
  HttpRequest native;
  const auto response = fixture.Send(fixture.Read("models.list"), [&](const HttpRequest& request) {
    native = request;
    return HttpResponse{.body = R"({"items":[{"id":"one"}]})"};
  });
  const auto result = Json::parse(response.body).at("result");
  Expect(result.at("isError") == false &&
             result.at("structuredContent").at("data").at("items").at(0).at("id") == "one" &&
             Json::parse(result.at("content").at(0).at("text").get<std::string>()) ==
                 result.at("structuredContent"),
         "wrong result: " + response.body);
  Expect(native.mcp_identity && native.mcp_identity->read_only &&
             !native.headers.contains("authorization"),
         "the module did not get the identity of the key");

  const auto failed = fixture.Send(fixture.Read("models.list"), [](const HttpRequest&) {
    return HttpResponse{.status_code = 500, .body = R"({"message":"no"})"};
  });
  Expect(Json::parse(failed.body).at("result").at("isError") == true,
         "a refusal of the module is not an error");
  const auto forbidden = fixture.Send(fixture.Read("knowledge.graph.overview"));
  const auto refusal = Json::parse(forbidden.body).at("result");
  Expect(forbidden.status_code == 200 && refusal.at("isError") == true &&
             refusal.at("structuredContent").at("code") == "operation_forbidden",
         "a key used a module without a permission: " + forbidden.body);
  const auto audit = naim::controller::McpKeys(fixture.Database()).AuditList(fixture.KeyId());
  Expect(audit.size() == 4 && audit.at(0).at("operation") == "knowledge.graph.overview" &&
             audit.at(0).at("status") == 403,
         "wrong audit: " + audit.dump());
}

// The owner revokes the key during the first call of a batch.
void TestRevocation(const Fixture& fixture) {
  constexpr std::size_t kRevoked = 5;
  const auto& issued = fixture.Key(kRevoked);
  int calls = 0;
  const auto call = Json::parse(fixture.Read("models.list").body);
  const auto request = fixture.As(kRevoked, fixture.Request(Json::array({call, call})));
  const auto response = fixture.Send(request, [&](const HttpRequest&) {
    ++calls;
    naim::controller::McpKeys keys(fixture.Database());
    const std::string id = issued.at("key").at("id");
    keys.Update(id, {{"revision", keys.Read(id).at("revision")}, {"revoked", true}});
    return HttpResponse{.body = "{}"};
  });
  const auto answers = Json::parse(response.body);
  Expect(calls == 1 && answers.at(0).contains("result") &&
             answers.at(1).at("error").at("message").get<std::string>().contains("revoked"),
         "a revoked key ran a call: " + response.body);
}

void TestLimit(const Fixture& fixture) {
  constexpr int kLimitOfKey = 16;
  constexpr int kKeys = 4;
  std::promise<void> release;
  const auto released = release.get_future().share();
  std::atomic<int> active{0};
  const McpDispatch wait = [&](const HttpRequest&) {
    ++active;
    released.wait();
    return HttpResponse{.body = "{}"};
  };
  std::vector<std::future<HttpResponse>> calls;
  // Each key takes all its places. Keeps the answers to a ping of this key and of the next one.
  std::vector<HttpResponse> busy;
  for (int key = 0; key < kKeys; ++key) {
    for (int call = 0; call < kLimitOfKey; ++call) {
      calls.push_back(std::async(std::launch::async, [&, key] {
        return fixture.Send(fixture.As(key, fixture.Read("models.list")), wait);
      }));
    }
    for (int turn = 0; turn < 3000 && active < (key + 1) * kLimitOfKey; ++turn) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    busy.push_back(fixture.Send(fixture.As(key, fixture.Ping())));
    busy.push_back(fixture.Send(fixture.As(key + 1, fixture.Ping())));
  }
  release.set_value();
  for (auto& call : calls) {
    Expect(call.get().status_code == 200, "a call below the limit failed");
  }
  Expect(busy.at(0).status_code == 429 && busy.at(0).headers.at("Retry-After") == "1" &&
             Json::parse(busy.at(0).body).at("code") == "mcp_key_busy",
         "there is no limit for a key: " + busy.at(0).body);
  Expect(busy.at(1).status_code == 200, "a key took the places of another key");
  Expect(busy.back().status_code == 503 && Json::parse(busy.back().body).at("code") == "mcp_busy",
         "there is no limit for all keys: " + busy.back().body);
  Expect(fixture.Send(fixture.Ping()).status_code == 200, "the limit did not end");
}

void TestPlaces() {
  naim::controller::McpRequestLimit limit(2);
  auto first = limit.Enter("a");
  const auto second = limit.Enter("a");
  Expect(first && second && !limit.Enter("a") && limit.Enter("b"), "wrong count of a name");
  first.reset();
  Expect(limit.Enter("a") != nullptr, "a request that ended keeps its place");
}

}  // namespace

int mcp_endpoint_tests() {
  const Fixture fixture;
  TestAddresses(fixture);
  TestKeys(fixture);
  TestMessages(fixture);
  TestCalls(fixture);
  TestRevocation(fixture);
  TestLimit(fixture);
  TestPlaces();
  HttpRequest other;
  other.path = "/mcp/a";
  Expect(!McpEndpoint(fixture.Database(), naim::test::kDefaultSettings)
              .TryHandle(RoutedRequest(other), {}),
         "the endpoint answers another path");
  return 0;
}

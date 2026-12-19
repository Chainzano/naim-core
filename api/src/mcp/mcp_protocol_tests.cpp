#include "naim/api/mcp/mcp_protocol.h"

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "naim/api/mcp/mcp_callers.h"
#include "naim/api/mcp/mcp_tools.h"

namespace {

using naim::controller::McpAnswer;
using naim::controller::McpHeaders;
using naim::controller::McpProtocol;
using Json = nlohmann::json;

constexpr auto kModern = "2026-07-28";
constexpr const McpHeaders* kNoTransportHeaders = nullptr;

void Expect(const bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("mcp_protocol_tests: " + message);
  }
}

class Tools final : public naim::controller::McpToolRunner {
 public:
  Json Run(const std::string& tool, const Json& arguments) override {
    ++calls;
    if (arguments.value("operation", "") == "broken") {
      throw std::runtime_error("no controller");
    }
    return {{"content", Json::array()},
            {"structuredContent", {{"tool", tool}}},
            {"isError", false}};
  }

  int calls = 0;
};

Json Request(const std::string& method, const Json& params = nullptr) {
  Json request{{"jsonrpc", "2.0"}, {"id", 7}, {"method", method}};
  if (!params.is_null()) {
    request["params"] = params;
  }
  return request;
}

Json Modern(const std::string& method, Json params = Json::object(),
            const std::string& version = kModern) {
  params["_meta"] = {{"io.modelcontextprotocol/protocolVersion", version},
                     {"io.modelcontextprotocol/clientCapabilities", Json::object()}};
  return Request(method, params);
}

void ExpectError(const McpAnswer& answer, const int status, const int code, const Json& id,
                 const std::string& what) {
  Expect(answer.status == status && answer.body && answer.body->contains("error") &&
             answer.body->at("error").at("code") == code && answer.body->at("id") == id,
         what + ": HTTP " + std::to_string(answer.status) + " " +
             (answer.body ? answer.body->dump() : "no answer"));
}

void TestOldClients() {
  Tools tools;
  const McpProtocol protocol(tools);
  const McpHeaders none;
  const McpHeaders headers{.version = "2025-11-25"};
  const auto result = [&](const Json& request, const McpHeaders* with) {
    const auto answer = protocol.Handle(request, with);
    Expect(answer.status == 200 && answer.body && answer.body->contains("result") &&
               answer.body->at("id") == 7 && answer.body->at("jsonrpc") == "2.0",
           "no result: " + (answer.body ? answer.body->dump() : "no answer"));
    return answer.body->at("result");
  };

  for (const auto* version : {"2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"}) {
    const auto started = result(Request("initialize", {{"protocolVersion", version}}), &none);
    Expect(started.at("protocolVersion") == version &&
               started.at("serverInfo").at("name") == "naim" &&
               started.at("capabilities").contains("tools"),
           "wrong answer to initialize: " + started.dump());
  }
  for (const auto* version : {"1999-01-01", kModern}) {
    Expect(result(Request("initialize", {{"protocolVersion", version}}), &none)
                   .at("protocolVersion") == "2025-11-25",
           "initialize does not offer the last version with a handshake");
  }
  Expect(result(Request("ping"), &headers).empty(), "wrong answer to ping");
  for (const auto* with : {&none, &headers, kNoTransportHeaders}) {
    const auto listed = result(Request("tools/list"), with);
    Expect(listed.at("tools").size() == 4 && !listed.contains("resultType") &&
               listed.dump().size() < 8000,
           "wrong list of tools");
  }
  Expect(result(Request("tools/call",
                        {{"name", "naim_read"}, {"arguments", {{"operation", "a"}}}}),
                &headers)
                 .at("structuredContent")
                 .at("tool") == "naim_read",
         "wrong tool");
  // This tool has no necessary argument.
  result(Request("tools/call", {{"name", "naim_discover"}}), &headers);

  const auto refuses = [&](const Json& request, const int code, const std::string& what) {
    ExpectError(protocol.Handle(request, &headers), 200, code, 7, what);
  };
  refuses(Request("initialize"), -32602, "initialize without a version");
  refuses(Request("resources/list"), -32601, "unknown method");
  refuses(Request("tools/call", {{"name", "nope"}}), -32602, "unknown tool");
  refuses(Request("tools/call", Json::object()), -32602, "call without a name");
  refuses(Request("tools/call", {{"name", "naim_read"}, {"arguments", {{"operation", "broken"}}}}),
          -32603, "failed runner");
  const McpHeaders unknown{.version = "1900-01-01"};
  ExpectError(protocol.Handle(Request("tools/list"), &unknown), 400, -32022, 7,
              "unknown version header");
}

void TestArguments() {
  Tools tools;
  const McpProtocol protocol(tools);
  const auto call = [&](const std::string& tool, const Json& arguments) {
    const auto answer = protocol.Handle(
        Request("tools/call", {{"name", tool}, {"arguments", arguments}}), kNoTransportHeaders);
    Expect(answer.status == 200 && answer.body->contains("result"),
           "the arguments of " + tool + " gave a protocol error");
    return answer.body->at("result");
  };
  const auto options = [](const Json& value) { return Json{{"options", value}}; };
  const std::vector<std::pair<std::string, Json>> wrong{
      {"naim_discover", {{"unknown", 1}}},
      {"naim_discover", {{"module", 5}}},
      {"naim_discover", {{"query", std::string(100000, 'x')}}},
      {"naim_discover", options({{"limit", 0}})},
      {"naim_discover", options({{"limit", 101}})},
      {"naim_discover", options({{"offset", -1}})},
      {"naim_discover", options({{"select", std::vector<std::string>(21, "/a")}})},
      {"naim_discover", options({{"unknown", 1}})},
      {"naim_discover", Json::array()},
      {"naim_describe", Json::object()},
      {"naim_read", {{"operation", ""}}},
      {"naim_read", {{"operation", "a"}, {"arguments", 5}}},
      {"naim_read", {{"operation", "a"}, {"request_id", "b"}}},
      {"naim_apply", {{"operation", "a"}}},
      {"naim_apply", {{"operation", "a"}, {"request_id", std::string(129, 'x')}}},
  };
  for (const auto& [tool, arguments] : wrong) {
    const auto result = call(tool, arguments);
    const std::string text = result.at("content").at(0).at("text");
    Expect(result.at("isError") == true && !result.contains("structuredContent") &&
               text.size() < 600,
           tool + " accepted " + arguments.dump().substr(0, 200));
  }
  Expect(tools.calls == 0, "wrong arguments reached a tool");
  const Json right{{"operation", "a"},
                   {"request_id", "b"},
                   {"arguments", {{"id", "c"}, {"body", {{"free", Json::array({1})}}}}},
                   {"options", {{"select", Json::array({"/a"})}, {"limit", 5}, {"detail", true}}}};
  Expect(call("naim_apply", right).at("isError") == false,
         "right arguments did not reach the tool");
}

// The reason can have the arguments of the caller.
void TestCutReason() {
  std::string text;
  for (int letter = 0; letter < 1000; ++letter) {
    text += "\u0436";
  }
  for (const std::string start : {"", "a"}) {
    const auto reason = naim::controller::McpTools::ArgumentError(
        "naim_read", {{"operation", "a"}, {start + text, 1}});
    Expect(reason && reason->size() <= 500 && reason->size() >= 498 &&
               Json::accept(Json(*reason).dump()),
           "a reason is too long or has a half character");
  }
}

void TestModernResults() {
  Tools tools;
  const McpProtocol protocol(tools);
  for (const auto* method : {"server/discover", "tools/list"}) {
    const McpHeaders with{.version = kModern, .method = method};
    for (const auto* transport : {&with, kNoTransportHeaders}) {
      const auto answer = protocol.Handle(Modern(method), transport);
      const auto result = answer.body->value("result", Json::object());
      Expect(answer.status == 200 && result.value("resultType", "") == "complete" &&
                 result.at("ttlMs") > 0 && result.at("cacheScope") == "public" &&
                 result.at("_meta").at("io.modelcontextprotocol/serverInfo").at("name") == "naim",
             std::string("wrong answer to ") + method);
    }
  }
  const auto discovered =
      protocol.Handle(Modern("server/discover"), kNoTransportHeaders).body->at("result");
  Expect(discovered.at("supportedVersions").at(0) == kModern &&
             discovered.at("capabilities").contains("tools"),
         "server/discover does not offer the version");
}

void TestModernCalls() {
  Tools tools;
  const McpProtocol protocol(tools);
  McpHeaders headers{.version = kModern, .method = "tools/call"};
  const auto read =
      Modern("tools/call", {{"name", "naim_read"}, {"arguments", {{"operation", "a"}}}});
  for (const auto* name : {"naim_read", "=?base64?bmFpbV9yZWFk?="}) {
    headers.name = name;
    const auto result = protocol.Handle(read, &headers).body->at("result");
    Expect(result.at("resultType") == "complete" && result.at("isError") == false &&
               !result.contains("ttlMs"),
           "wrong answer to tools/call");
  }
  for (const auto* name : {"naim_apply", "=?base64?!?=", "=?base64?="}) {
    headers.name = name;
    ExpectError(protocol.Handle(read, &headers), 400, -32020, 7,
                std::string("wrong Mcp-Name ") + name);
  }
  headers.name.reset();
  ExpectError(protocol.Handle(read, &headers), 400, -32020, 7, "no Mcp-Name");
  headers.name = "nope";
  ExpectError(protocol.Handle(Modern("tools/call", {{"name", "nope"}}), &headers), 200, -32602, 7,
              "unknown tool");
}

void TestModernErrors() {
  Tools tools;
  const McpProtocol protocol(tools);
  for (const auto* method : {"ping", "initialize", "subscriptions/listen", "a/b"}) {
    const McpHeaders with{.version = kModern, .method = method};
    ExpectError(protocol.Handle(Modern(method), &with), 404, -32601, 7, method);
  }
  const auto list = Modern("tools/list");
  const auto refuses = [&](const Json& request, const McpHeaders& headers, const int code,
                           const std::string& what) {
    ExpectError(protocol.Handle(request, &headers), 400, code, 7, what);
  };
  const McpHeaders right{.version = kModern, .method = "tools/list"};
  const McpHeaders old{.version = "2025-11-25", .method = "tools/list"};
  refuses(list, {}, -32020, "no version header");
  refuses(list, old, -32020, "another version in the header");
  refuses(list, {.version = kModern}, -32020, "no Mcp-Method");
  refuses(list, {.version = kModern, .method = "tools/call"}, -32020,
          "another method in the header");
  refuses(Request("tools/list"), right, -32602, "no params._meta");
  auto no_capabilities = list;
  no_capabilities["params"]["_meta"].erase("io.modelcontextprotocol/clientCapabilities");
  refuses(no_capabilities, right, -32602, "no client capabilities");

  const McpHeaders future{.version = "2099-01-01", .method = "tools/list"};
  for (const auto* transport : {&future, kNoTransportHeaders}) {
    const auto refused =
        protocol.Handle(Modern("tools/list", Json::object(), "2099-01-01"), transport);
    ExpectError(refused, 400, -32022, 7, "unknown version");
    const auto& data = refused.body->at("error").at("data");
    Expect(data.at("requested") == "2099-01-01" && data.at("supported").at(0) == kModern,
           "the client cannot select another version");
  }
  const auto listed = protocol.Handle(Modern("tools/list", Json::object(), "2025-11-25"), &old);
  Expect(listed.status == 200 && !listed.body->at("result").contains("resultType"),
         "an old version in params._meta does not work");
}

void TestMessages() {
  Tools tools;
  const McpProtocol protocol(tools);
  const McpHeaders none;
  const McpHeaders modern{.version = kModern};
  const std::vector<Json> silent{{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}},
                                 {{"jsonrpc", "2.0"}, {"id", 1}, {"result", Json::object()}},
                                 {{"jsonrpc", "2.0"}, {"id", 1}, {"error", Json::object()}}};
  for (const auto& message : silent) {
    for (const auto* headers : {&none, &modern}) {
      const auto answer = protocol.Handle(message, headers);
      Expect(answer.status == 202 && !answer.body, "an answer to " + message.dump());
    }
  }
  for (const auto* version : {"2099-01-01", ""}) {
    const McpHeaders unsupported{.version = version};
    ExpectError(protocol.Handle(silent.front(), &unsupported), 400, -32022, nullptr,
                "a notification of another version");
  }
  const std::vector<Json> wrong{5,
                                nullptr,
                                Json::object(),
                                {{"jsonrpc", "1.0"}, {"method", "ping"}},
                                {{"jsonrpc", "2.0"}, {"id", 1}},
                                {{"jsonrpc", "2.0"}, {"id", 1}, {"method", 5}},
                                {{"jsonrpc", "2.0"}, {"id", nullptr}, {"method", "ping"}},
                                {{"jsonrpc", "2.0"}, {"id", 1.5}, {"method", "ping"}}};
  for (const auto& message : wrong) {
    ExpectError(protocol.Handle(message, &none), 400, -32600, nullptr, message.dump());
  }
  const std::vector<Json> wrong_params{
      5, Json::array(), {{"_meta", 5}}, {{"_meta", {{"io.modelcontextprotocol/protocolVersion", 5}}}}};
  for (const auto& params : wrong_params) {
    ExpectError(protocol.Handle(Request("tools/list", params), &none), 400, -32602, 7,
                "params " + params.dump());
  }
  ExpectError(McpProtocol::ParseError(), 400, -32700, nullptr, "wrong JSON");
  auto named = Request("ping");
  named["id"] = "a";
  Expect(protocol.Handle(named, &none).body->at("id") == "a", "the answer has another id");
}

void TestBatches() {
  Tools tools;
  const McpProtocol protocol(tools);
  const McpHeaders none;
  const Json notification{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}};
  const auto batch = protocol.Handle(Json::array({Request("ping"), notification, 5}), &none);
  Expect(batch.status == 200 && batch.body->size() == 2 && batch.body->at(0).contains("result") &&
             batch.body->at(1).at("error").at("code") == -32600,
         "wrong answer to a batch");
  const auto quiet = protocol.Handle(Json::array({notification}), &none);
  Expect(quiet.status == 202 && !quiet.body, "an answer to a batch of notifications");
  const McpHeaders newer{.version = "2025-06-18"};
  ExpectError(protocol.Handle(Json::array({Request("ping")}), &newer), 400, -32600, nullptr,
              "a batch of a version without batches");
  const McpHeaders unknown{.version = "2020-01-01"};
  ExpectError(protocol.Handle(Json::array({notification}), &unknown), 400, -32600, nullptr,
              "a batch of an unknown version");
  ExpectError(protocol.Handle(Json::array(), &none), 400, -32600, nullptr, "an empty batch");
  ExpectError(protocol.Handle(Json(std::vector<Json>(51, Request("ping"))), &none), 400, -32600,
              nullptr, "a large batch");
}

void TestHostNames() {
  using naim::controller::McpCallers;
  Expect(McpCallers::HostName("NAIM.Example:443") == "naim.example" &&
             McpCallers::HostName("[::1]:18080") == "[::1]" &&
             McpCallers::HostName("127.0.0.1") == "127.0.0.1",
         "wrong host name");
  for (const auto* header : {"", "a b", "a/b", "user@a", "a:b", "::1", "a:1:2"}) {
    Expect(!McpCallers::HostName(header), std::string("accepted the host ") + header);
  }
}

}  // namespace

int mcp_protocol_tests() {
  TestOldClients();
  TestArguments();
  TestCutReason();
  TestModernResults();
  TestModernCalls();
  TestModernErrors();
  TestMessages();
  TestBatches();
  TestHostNames();
  return 0;
}

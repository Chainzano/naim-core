#include "naim/api/mcp/mcp_protocol.h"

#include <algorithm>
#include <exception>
#include <utility>

#include "naim/api/mcp/mcp_tools.h"
#include "naim/security/crypto_utils.h"
#include "naim/text/json_depth.h"

namespace naim::controller {

namespace {

constexpr auto kModernVersion = "2026-07-28";
// The version of a client that sends no version header.
constexpr auto kDefaultVersion = "2025-03-26";
constexpr auto kVersionField = "io.modelcontextprotocol/protocolVersion";
constexpr auto kCapabilitiesField = "io.modelcontextprotocol/clientCapabilities";
constexpr auto kServerField = "io.modelcontextprotocol/serverInfo";
constexpr std::size_t kMaxBatch = 50;
// The list of the tools changes only with a new version of NAIM.
constexpr int kCacheMilliseconds = 3600000;

}  // namespace

McpProtocol::McpProtocol(McpToolRunner& tools) : tools_(tools) {}

McpAnswer McpProtocol::ParseError() {
  return Error(nullptr, {McpProtocolError::kParse, 400, "The message is not valid JSON."});
}

McpAnswer McpProtocol::DepthError() {
  return Error(nullptr, {McpProtocolError::kInvalidRequest, 400,
                         "The message has more than " + std::to_string(JsonDepth::kMaxLevels) +
                             " levels of objects and arrays."});
}

McpAnswer McpProtocol::Handle(const Json& message, const McpHeaders* headers) const {
  return message.is_array() ? HandleBatch(message, headers) : HandleOne(message, headers);
}

// Only the versions up to 2025-03-26 have batches.
McpAnswer McpProtocol::HandleBatch(const Json& messages, const McpHeaders* headers) const {
  const auto version = headers != nullptr ? headers->version : std::nullopt;
  const bool permitted =
      !version || (std::ranges::contains(OldVersions(), *version) && *version <= kDefaultVersion);
  if (!permitted || messages.empty() || messages.size() > kMaxBatch) {
    return Error(nullptr, {McpProtocolError::kInvalidRequest, 400,
                           "Send one message, or up to 50 messages with version 2025-03-26."});
  }
  auto answers = Json::array();
  for (const auto& message : messages) {
    if (auto answer = HandleOne(message, headers); answer.body) {
      answers.push_back(std::move(*answer.body));
    }
  }
  return answers.empty() ? McpAnswer{.status = 202} : McpAnswer{.body = std::move(answers)};
}

McpAnswer McpProtocol::HandleOne(const Json& message, const McpHeaders* headers) const {
  Json id;
  try {
    const auto* request_id = RequestId(message);
    if (request_id == nullptr) {
      if (headers != nullptr && headers->version) {
        CheckSupported(*headers->version);
      }
      return {.status = 202};
    }
    id = *request_id;
    const auto version = Version(message, headers);
    const std::string method = message.at("method");
    const auto params = message.value("params", Json::object());
    auto result =
        version == kModernVersion ? ModernResult(method, params) : OldResult(method, params);
    return {.body = Json{{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}}};
  } catch (const McpProtocolError& error) {
    return Error(id, error);
  } catch (const std::exception& error) {
    return Error(id, {McpProtocolError::kInternal, 200, error.what()});
  }
}

const nlohmann::json* McpProtocol::RequestId(const Json& message) {
  const McpProtocolError invalid(McpProtocolError::kInvalidRequest, 400,
                                 "The message is not a JSON-RPC 2.0 message.");
  if (!message.is_object() || message.value("jsonrpc", Json()) != "2.0") {
    throw invalid;
  }
  const bool answer = message.contains("result") || message.contains("error");
  if (!message.contains("method") ? !answer : !message.at("method").is_string()) {
    throw invalid;
  }
  if (!message.contains("method") || !message.contains("id")) {
    return nullptr;
  }
  const auto& id = message.at("id");
  if (!id.is_string() && !id.is_number_integer()) {
    throw invalid;
  }
  return &id;
}

std::string McpProtocol::Version(const Json& message, const McpHeaders* headers) {
  const auto params = message.value("params", Json::object());
  const auto meta = params.is_object() ? params.value("_meta", Json::object()) : Json();
  const auto field = meta.is_object() ? meta.value(kVersionField, Json()) : Json();
  if (!meta.is_object() || (!field.is_null() && !field.is_string())) {
    throw McpProtocolError(McpProtocolError::kInvalidParams, 400,
                           "params, params._meta or the protocol version has a wrong type.");
  }
  const auto header = headers != nullptr ? headers->version : std::nullopt;
  if (field.is_string() && headers != nullptr && header != field.get<std::string>()) {
    throw McpProtocolError(McpProtocolError::kHeaderMismatch, 400,
                           "The header MCP-Protocol-Version does not agree with the message.");
  }
  const auto version =
      field.is_string() ? field.get<std::string>() : header.value_or(kDefaultVersion);
  CheckSupported(version);
  if (version == kModernVersion) {
    CheckModernRequest(message, headers);
  }
  return version;
}

void McpProtocol::CheckSupported(const std::string& version) {
  if (version != kModernVersion && !std::ranges::contains(OldVersions(), version)) {
    throw McpProtocolError(McpProtocolError::kUnsupportedVersion, 400,
                           "Unsupported protocol version",
                           {{"supported", SupportedVersions()}, {"requested", version}});
  }
}

void McpProtocol::CheckModernRequest(const Json& message, const McpHeaders* headers) {
  const auto params = message.value("params", Json::object());
  const auto meta = params.value("_meta", Json::object());
  if (!meta.contains(kVersionField) || !meta.value(kCapabilitiesField, Json()).is_object()) {
    throw McpProtocolError(
        McpProtocolError::kInvalidParams, 400,
        std::string("params._meta must have ") + kVersionField + " and " + kCapabilitiesField);
  }
  if (headers == nullptr) {
    return;
  }
  const std::string method = message.at("method");
  if (headers->method != method) {
    throw McpProtocolError(McpProtocolError::kHeaderMismatch, 400,
                           "The header Mcp-Method does not agree with the message.");
  }
  if (method == "tools/call" &&
      (!headers->name || params.value("name", Json()) != Decode(*headers->name))) {
    throw McpProtocolError(McpProtocolError::kHeaderMismatch, 400,
                           "The header Mcp-Name does not agree with the message.");
  }
}

// A name that a header cannot have is in the form =?base64?...?=.
std::string McpProtocol::Decode(const std::string& header) {
  const std::string start = "=?base64?";
  const std::string end = "?=";
  if (!header.starts_with(start) || !header.ends_with(end) ||
      header.size() < start.size() + end.size()) {
    return header;
  }
  try {
    const auto bytes = naim::DecodeBytesBase64(
        header.substr(start.size(), header.size() - start.size() - end.size()));
    return {bytes.begin(), bytes.end()};
  } catch (const std::exception&) {
    return header;
  }
}

const std::vector<std::string>& McpProtocol::OldVersions() {
  static const std::vector<std::string> versions{"2025-11-25", "2025-06-18", "2025-03-26",
                                                 "2024-11-05"};
  return versions;
}

nlohmann::json McpProtocol::SupportedVersions() {
  auto versions = Json::array({kModernVersion});
  for (const auto& version : OldVersions()) {
    versions.push_back(version);
  }
  return versions;
}

nlohmann::json McpProtocol::ServerInfo() { return {{"name", "naim"}, {"version", "1.0.0"}}; }

nlohmann::json McpProtocol::OldResult(const std::string& method, const Json& params) const {
  if (method == "initialize") {
    return Initialize(params);
  }
  if (method == "ping") {
    return Json::object();
  }
  if (method == "tools/list") {
    return {{"tools", McpTools::List()}};
  }
  if (method == "tools/call") {
    return CallTool(params);
  }
  throw McpProtocolError(McpProtocolError::kMethodNotFound, 200, "Method not found");
}

nlohmann::json McpProtocol::ModernResult(const std::string& method, const Json& params) const {
  Json result;
  if (method == "server/discover") {
    result = {{"supportedVersions", SupportedVersions()},
              {"capabilities", {{"tools", Json::object()}}}};
  } else if (method == "tools/list") {
    result = {{"tools", McpTools::List()}};
  } else if (method == "tools/call") {
    result = CallTool(params);
  } else {
    throw McpProtocolError(McpProtocolError::kMethodNotFound, 404, "Method not found");
  }
  if (method != "tools/call") {
    result["ttlMs"] = kCacheMilliseconds;
    result["cacheScope"] = "public";
  }
  result["resultType"] = "complete";
  result["_meta"] = {{kServerField, ServerInfo()}};
  return result;
}

nlohmann::json McpProtocol::Initialize(const Json& params) {
  const auto requested = params.value("protocolVersion", Json());
  if (!requested.is_string()) {
    throw McpProtocolError(McpProtocolError::kInvalidParams, 200,
                           "initialize must have a protocolVersion.");
  }
  const auto& versions = OldVersions();
  const bool known = std::ranges::find(versions, requested.get<std::string>()) != versions.end();
  return {{"protocolVersion", known ? requested : Json(versions.front())},
          {"capabilities", {{"tools", Json::object()}}},
          {"serverInfo", ServerInfo()}};
}

nlohmann::json McpProtocol::CallTool(const Json& params) const {
  const auto name = params.value("name", Json());
  if (!name.is_string()) {
    throw McpProtocolError(McpProtocolError::kInvalidParams, 200, "tools/call must have a name.");
  }
  const auto tool = name.get<std::string>();
  if (!McpTools::Has(tool)) {
    throw McpProtocolError(McpProtocolError::kInvalidParams, 200, "Unknown tool");
  }
  const auto arguments = params.value("arguments", Json::object());
  if (const auto reason = McpTools::ArgumentError(tool, arguments)) {
    // The model can correct its arguments, so this is a result and not an
    // error of the protocol.
    const Json content{{"type", "text"},
                       {"text", "Invalid arguments for tool " + tool + ": " + *reason}};
    return {{"content", Json::array({content})}, {"isError", true}};
  }
  return tools_.Run(tool, arguments);
}

McpAnswer McpProtocol::Error(const Json& id, const McpProtocolError& error) {
  Json body{{"code", error.code()}, {"message", error.what()}};
  if (!error.data().is_null()) {
    body["data"] = error.data();
  }
  return {.status = error.http_status(),
          .body = Json{{"jsonrpc", "2.0"}, {"id", id}, {"error", std::move(body)}}};
}

}  // namespace naim::controller

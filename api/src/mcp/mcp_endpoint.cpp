#include "naim/api/mcp/mcp_endpoint.h"

#include <exception>
#include <regex>
#include <utility>

#include "naim/api/http/route_actions.h"
#include "naim/api/mcp/mcp_key_tool_runner.h"
#include "naim/api/mcp/mcp_protocol.h"
#include "naim/api/mcp/mcp_tool_calls.h"
#include "naim/http/http_request_reader.h"

namespace naim::controller {

namespace {

constexpr auto kReplace = nlohmann::json::error_handler_t::replace;
constexpr std::size_t kMaxRequestBytes = 2 * 1024 * 1024;
constexpr std::size_t kMaxActive = 64;
// One client must not take all places.
constexpr std::size_t kMaxActiveOfKey = 16;

}  // namespace

McpEndpoint::McpEndpoint(std::string database, const ControlNodeSettings& settings)
    : database_(std::move(database)),
      callers_(settings.mcp, settings.sign_in.origin),
      all_requests_(kMaxActive),
      key_requests_(kMaxActiveOfKey) {}

std::optional<HttpResponse> McpEndpoint::TryHandle(const RoutedRequest& request,
                                                   const McpDispatch& dispatch) const {
  static const RouteActions<bool> actions{{"mcp-transport.endpoint", true}};
  if (!actions.HasPath(request)) {
    return std::nullopt;
  }
  if (auto refusal = CheckCaller(request.http())) {
    return refusal;
  }
  const auto place = all_requests_.Enter("");
  if (!place) {
    return Refuse(503, "mcp_busy", {{"Retry-After", "1"}});
  }
  return Answer(request.http(), dispatch);
}

std::optional<HttpResponse> McpEndpoint::CheckCaller(const HttpRequest& request) const {
  // A key in an address goes into logs.
  if (!request.query_params.empty()) {
    return Refuse(404, "not_found");
  }
  const auto host = McpCallers::HostName(HttpRequestReader::Header(request, "host").value_or(""));
  if (!host) {
    return Refuse(400, "invalid_host");
  }
  if (!callers_.AllowsHost(*host)) {
    return Refuse(403, "host_forbidden");
  }
  const auto origin = HttpRequestReader::Header(request, "origin");
  if (origin && !callers_.AllowsOrigin(*origin)) {
    return Refuse(403, "origin_forbidden");
  }
  static const std::regex kKey("Bearer naim_(key|mcp|sa)_.*");
  const auto key = HttpRequestReader::Header(request, "authorization").value_or("");
  if (key.size() > 300 || !std::regex_match(key, kKey)) {
    return RefuseKey("mcp_key_required");
  }
  return std::nullopt;
}

HttpResponse McpEndpoint::Answer(const HttpRequest& request, const McpDispatch& dispatch) const {
  const auto secret = HttpRequestReader::BearerToken(request).value();
  std::optional<McpToolCalls> calls;
  std::string key_id;
  try {
    calls.emplace(database_, dispatch);
    key_id = calls->Authenticate(secret).at("id");
  } catch (const McpKeyAuthenticationError&) {
    return RefuseKey("mcp_key_invalid");
  } catch (const std::exception&) {
    return Refuse(503, "mcp_authorization_unavailable");
  }
  const auto place = key_requests_.Enter(key_id);
  if (!place) {
    return Refuse(429, "mcp_key_busy", {{"Retry-After", "1"}});
  }
  if (auto refusal = CheckMessage(request)) {
    return *refusal;
  }
  McpKeyToolRunner tools(*calls, secret, request.remote_address);
  const McpHeaders headers{.version = HttpRequestReader::Header(request, "mcp-protocol-version"),
                           .method = HttpRequestReader::Header(request, "mcp-method"),
                           .name = HttpRequestReader::Header(request, "mcp-name")};
  const auto message = nlohmann::json::parse(request.body, nullptr, false);
  const auto answer = message.is_discarded() ? McpProtocol::ParseError()
                                             : McpProtocol(tools).Handle(message, &headers);
  // A header of the caller can have a byte that is not UTF-8.
  return Reply(answer.status, answer.body ? answer.body->dump(-1, ' ', false, kReplace) : "");
}

std::optional<HttpResponse> McpEndpoint::CheckMessage(const HttpRequest& request) {
  if (request.method != "POST") {
    return Refuse(405, "method_not_allowed", {{"Allow", "POST"}});
  }
  static const std::regex kJson(R"(application/json\s*(;.*)?)", std::regex::icase);
  const auto type = HttpRequestReader::Header(request, "content-type").value_or("");
  if (type.size() > 300 || !std::regex_match(type, kJson)) {
    return Refuse(415, "json_required");
  }
  if (!AcceptsJson(request)) {
    return Refuse(406, "json_answer_only");
  }
  if (request.body.size() > kMaxRequestBytes) {
    return Refuse(413, "request_too_large");
  }
  return std::nullopt;
}

// The specification wants application/json and text/event-stream here. The
// endpoint never sends a stream, so the first one is sufficient.
bool McpEndpoint::AcceptsJson(const HttpRequest& request) {
  const auto accept = HttpRequestReader::Header(request, "accept").value_or("*/*");
  return accept.contains("application/json") || accept.contains("application/*") ||
         accept.contains("*/*");
}

HttpResponse McpEndpoint::Refuse(const int status, const std::string& code,
                                 const std::map<std::string, std::string>& headers) {
  return Reply(status, nlohmann::json{{"code", code}}.dump(), headers);
}

HttpResponse McpEndpoint::RefuseKey(const std::string& code) {
  return Refuse(401, code, {{"WWW-Authenticate", "Bearer realm=\"NAIM MCP\""}});
}

HttpResponse McpEndpoint::Reply(const int status, const std::string& body,
                                std::map<std::string, std::string> headers) {
  headers.insert({{"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"}});
  return {.status_code = status,
          .content_type = "application/json",
          .body = body,
          .headers = std::move(headers)};
}

}  // namespace naim::controller

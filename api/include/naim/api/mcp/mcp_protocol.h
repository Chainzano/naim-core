#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

#include "naim/api/mcp/mcp_answer.h"
#include "naim/api/mcp/mcp_headers.h"
#include "naim/api/mcp/mcp_protocol_error.h"
#include "naim/api/mcp/mcp_tool_runner.h"

namespace naim::controller {

// The Model Context Protocol without a transport. It keeps no state between
// the messages and serves two generations of clients:
// - version 2026-07-28: each request has its version and the capabilities of
//   the client in params._meta;
// - the versions before: the client starts with "initialize".
class McpProtocol final {
 public:
  explicit McpProtocol(McpToolRunner& tools);

  // nullptr: the transport has no headers.
  McpAnswer Handle(const nlohmann::json& message, const McpHeaders* headers) const;
  static McpAnswer ParseError();
  // The answer to a message above JsonDepth::kMaxLevels. Do not parse it.
  static McpAnswer DepthError();

 private:
  using Json = nlohmann::json;

  McpAnswer HandleBatch(const Json& messages, const McpHeaders* headers) const;
  McpAnswer HandleOne(const Json& message, const McpHeaders* headers) const;
  // nullptr: the message is a notification or an answer.
  static const Json* RequestId(const Json& message);
  // The version of the request. It also checks the headers and params._meta.
  static std::string Version(const Json& message, const McpHeaders* headers);
  // An unsupported version ends the request.
  static void CheckSupported(const std::string& version);
  static void CheckModernRequest(const Json& message, const McpHeaders* headers);
  static std::string Decode(const std::string& header);

  static const std::vector<std::string>& OldVersions();
  static Json SupportedVersions();
  static Json ServerInfo();

  Json OldResult(const std::string& method, const Json& params) const;
  Json ModernResult(const std::string& method, const Json& params) const;
  static Json Initialize(const Json& params);
  Json CallTool(const Json& params) const;
  static McpAnswer Error(const Json& id, const McpProtocolError& error);

  McpToolRunner& tools_;
};

}  // namespace naim::controller

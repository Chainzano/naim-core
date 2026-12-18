#pragma once

#include <map>
#include <optional>
#include <string>

// Set only by the in-process MCP dispatcher, never by HTTP headers or JSON.
struct McpRequestIdentity {
  int owner_user_id = 0;
  std::string key_id;
  bool read_only = false;
};

struct HttpRequest {
  std::string method = "GET";
  std::string path = "/";
  std::map<std::string, std::string> headers;
  std::map<std::string, std::string> query_params;
  std::string body;
  std::string remote_address;
  std::string listener_host;
  std::optional<McpRequestIdentity> mcp_identity;
};

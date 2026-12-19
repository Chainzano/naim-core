#pragma once

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <utility>

namespace naim::controller {

// A JSON-RPC error that ends an MCP request.
class McpProtocolError final : public std::runtime_error {
 public:
  static constexpr int kParse = -32700;
  static constexpr int kInvalidRequest = -32600;
  static constexpr int kMethodNotFound = -32601;
  static constexpr int kInvalidParams = -32602;
  static constexpr int kInternal = -32603;
  static constexpr int kHeaderMismatch = -32020;
  static constexpr int kUnsupportedVersion = -32022;

  McpProtocolError(const int code, const int http_status, const std::string& message,
                   nlohmann::json data = nullptr)
      : std::runtime_error(message),
        code_(code),
        http_status_(http_status),
        data_(std::move(data)) {}

  int code() const { return code_; }
  int http_status() const { return http_status_; }
  // null: the error has no data.
  const nlohmann::json& data() const { return data_; }

 private:
  int code_;
  int http_status_;
  nlohmann::json data_;
};

}  // namespace naim::controller

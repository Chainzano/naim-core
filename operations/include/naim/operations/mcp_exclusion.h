#pragma once

namespace naim::operations {

// The reasons why MCP does not offer an operation.
struct McpExclusion final {
  static constexpr const char* kConfirmation =
      "The operation removes a confirmation step. It is not a tool of its own for MCP clients.";
  static constexpr const char* kCredentials =
      "The operation manages users, sessions or secrets. Only a person does this.";
  static constexpr const char* kForwarded =
      "Another service defines the routes below this prefix. The operation has no input schema.";
  static constexpr const char* kNoModule =
      "The permissions of an MCP key have no module for this operation.";
  static constexpr const char* kNoSchema =
      "The operation has no reviewed input schema for MCP clients.";
  static constexpr const char* kStream =
      "An MCP call has one answer. It cannot keep a stream open.";
  static constexpr const char* kTransfer = "The operation moves files, not JSON.";
};

}  // namespace naim::operations
